#pragma once
// Two-way metadata sync between the local Library and zotero.org (spec §7.4).
// Pull: collections, then items/attachments/annotations changed since the stored library
// version, then deletions; each batch of 50 is one transaction, and the library version only
// advances once everything is in. Push: the Kindle's annotation deletions, then its creations
// and edits (spec §7.4), reading positions, the read tag of items marked read or unread, and plugin changes. Conflicts never upload or delete anything: Zotero's copy wins and the
// Kindle's side is kept locally, marked conflict.

#include "net/write_guard.h"
#include "plugins/events.h"
#include "store/library.h"
#include "zotero/api.h"

#include <functional>
#include <optional>
#include <set>
#include <string>

namespace zk {

class FileStore;

// An annotation as Zotero's API takes it (what push sends).
nlohmann::json annotationJson(const AnnotationRecord&);

struct SyncProgress {
    std::string phase;  // "collections", "items", "annotations", "deletions"
    int done = 0, total = 0;
    int64_t lib = 0;       // the library being synced (0 My Library, else the group ID)
    std::string library;   // its name ("" for My Library): "Syncing <library>…"
};

struct SyncReport {
    int itemsAdded = 0, itemsUpdated = 0, itemsRemoved = 0, annotations = 0, conflicts = 0;
    int pluginSent = 0, pluginRefused = 0;  // plugin changes that ended Sent / Refused in this push
    int64_t fromVersion = 0, toVersion = 0;
    std::optional<UserError> error;
    // What a pull changed, as plugin events (src/plugins/events.h): annotations created, changed
    // or deleted by Zotero, items marked read or unread there. Built on the sync worker's thread.
    // Empty for the first full sync of a library (`initial`), which tells plugins only that it
    // finished, and for the on-demand download of a book's annotations.
    std::vector<PluginEvent> pluginEvents;
    bool initial = false;  // this pull was the library's first full sync (fromVersion 0); merged: any library's
    // Groups whose pass failed (SyncService, zk-sync): scoped to the group, never the sync's `error`,
    // so My Library and the other groups go on. message is in the user's words, about the group.
    struct GroupError {
        int64_t lib = 0;
        std::string name, message;
        UserError error;
    };
    std::vector<GroupError> groupErrors;
    // What the user should hear though nothing failed (shown as a toast): e.g. a read tag Zotero
    // refused, dropped so the rest goes on.
    std::vector<std::string> notices;
};

// The WriteGuard's view of the plugin changes pending in `lib` (its plugin rules), as Zotero has
// each key: what both WriteGuards (the app's sync service and zk-sync) are given.
WriteGuard::PluginChanges pluginChangeShapes(Library& lib);

// One library's sync (My Library, or a group): everything it reads and writes is that library's
// (versions, objects, deletions, dirty annotations, read marks, plugin changes). An incoming object
// whose key another library already holds is skipped and logged. Settings (reading positions,
// feeds) are the user's own, so only My Library's engine pulls and pushes them, the positions of
// group files included (lastPageIndex_g<groupID>_<key>). A group the Kindle may not edit is never
// pushed to: its read marks stay on the Kindle, its plugin changes are refused.
class SyncEngine {
public:
    SyncEngine(ZoteroApi&, Library&, int64_t library = kMyLibrary);
    int64_t library() const { return libId_; }
    SyncReport pull(std::function<void(const SyncProgress&)> progress);
    SyncReport push(bool includeScribbles = true);
    int pendingChanges(bool includeScribbles = true);  // what push() would send: deletions, creations, edits, positions, read marks, plugin changes
    // On-demand annotations: called when a book is opened. Downloads the attachment's
    // annotations and keeps them in sync from then on (from the attachment's own library).
    SyncReport pullAnnotationsFor(const std::string& attachmentKey, std::function<void(const SyncProgress&)> progress);
    // The "Keep all highlights offline" setting. Off drops the downloaded annotations of books
    // not opened on the Kindle (never local edits or conflicts); on syncs all at the next pull.
    void setAllHighlightsOffline(bool on);
    // Whether a pull collects what it brought in for plugins (SyncReport::pluginEvents): asked at
    // the start of each pull; false (no plugin is on) builds nothing. Unset: always.
    void setPluginEventsWanted(std::function<bool()> wanted) { pluginEventsWanted_ = std::move(wanted); }
    // File storage and local cache directory for uploading Scribbles.pdf scratchpad notebooks.
    void setFileStore(FileStore* files, std::string filesDir) {
        fileStore_ = files;
        filesDir_ = std::move(filesDir);
    }

private:
    void pullInto(SyncReport&, const std::function<void(const SyncProgress&)>&);
    // Fetches `keys` in batches of 50, one transaction per batch. `accept` filters objects.
    bool fetchAndApply(const std::string& kind, const std::string& phase, const std::vector<std::string>& keys,
                       SyncReport&, const std::function<void(const SyncProgress&)>&,
                       const std::function<bool(const nlohmann::json&)>& accept = nullptr);
    void apply(const nlohmann::json& obj, SyncReport&);
    bool foreign(const std::string& key);  // held by another library: skipped (logged)
    void scope();                            // the API's library: this engine's
    void removeKey(const std::string& key, SyncReport&);
    // The file's unsent annotation edits become conflicts; refetch: Zotero's copies of those on
    // Zotero are queued to come again (not when the file itself is gone).
    int conflictUnsynced(const std::string& attachmentKey, bool refetch = true);
    bool pushOnce(SyncReport&, bool& preconditionFailed);
    bool pushDeletions(SyncReport&, bool& preconditionFailed);
    void pullTags(SyncReport&);
    void pullPositions(SyncReport&);
    std::vector<ReadingPosition> sendablePositions();
    bool pushPositions(SyncReport&, bool& preconditionFailed);
    bool pushReadMarks(SyncReport&);
    // Plugin changes (zk.zotero.*), in dependency order: creates first (batched), then the rest,
    // each against its object's version. A refused one never holds the others back.
    bool pushPluginChanges(SyncReport&);
    bool pushPluginCreates(SyncReport&, std::vector<PluginChange>, bool& preconditionFailed);
    bool pushPluginEdit(SyncReport&, const PluginChange&);
    bool pushAttachmentTrashes(SyncReport&);
    bool pushScribbles(SyncReport&);

    ZoteroApi& api_;
    Library& lib_;
    int64_t libId_ = kMyLibrary;
    FileStore* fileStore_ = nullptr;
    std::string filesDir_;
    plugins::Pulled pulled_;  // this pull's changes for plugins; kept only when collecting_
    bool collecting_ = false;
    std::function<bool()> pluginEventsWanted_;
    bool annotationEvents_ = true;  // false while annotations are only caught up on
    std::set<std::string> refetched_;  // Zotero's copies fetched again after a replaced file: not new to plugins
};

}  // namespace zk
