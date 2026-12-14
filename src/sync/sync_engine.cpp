#include "sync/sync_engine.h"

#include "core/log.h"
#include "docs/scribble_pdf.h"
#include "sync/file_store.h"
#include "sync/webdav.h"
#include "zotero/parse.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>

namespace zk {

using nlohmann::json;

namespace {

constexpr size_t kBatch = 50;
constexpr const char* kFeedsMeta = "zotero:feeds";  // Zotero's "feeds" setting, JSON; read by zk.library.feeds()

bool sameContent(const AnnotationRecord& a, const AnnotationRecord& b) {
    return a.type == b.type && a.text == b.text && a.comment == b.comment && a.color == b.color &&
           a.position == b.position && a.sortIndex == b.sortIndex && a.tags == b.tags;
}

bool trashed(const json& obj) {
    const json& d = obj.contains("data") ? obj["data"] : json::object();
    if (!d.is_object() || !d.contains("deleted")) return false;
    const json& v = d["deleted"];
    return (v.is_boolean() && v.get<bool>()) || (v.is_number() && v.get<double>() != 0);
}

int64_t versionOf(const json& obj) {
    return obj.contains("version") && obj["version"].is_number_integer() ? obj["version"].get<int64_t>() : 0;
}

bool isScribblesAttachmentObj(const AttachmentRecord& a, const json& obj) {
    if (a.filename == kScribblesFilename) return true;
    if (a.contentType == "application/pdf" && obj.is_object() && obj.contains("data") && obj["data"].is_object()) {
        const auto& d = obj["data"];
        if (d.contains("tags") && d["tags"].is_array()) {
            for (const auto& t : d["tags"]) {
                if (t.is_object() && t.value("tag", "") == kScribblesTag) return true;
            }
        }
    }
    return false;
}

// A title short enough for a toast: at most kMax bytes (never inside a UTF-8 character), with "…".
std::string shortTitle(std::string t) {
    constexpr size_t kMax = 40;
    if (t.empty()) return "Untitled";
    if (t.size() <= kMax) return t;
    size_t cut = kMax;
    while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) --cut;
    t.resize(cut);
    while (!t.empty() && t.back() == ' ') t.pop_back();
    return t + "\u2026";
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool deletedIn(const json& data) {
    if (!data.is_object() || !data.contains("deleted")) return false;
    const json& v = data["deleted"];
    return (v.is_boolean() && v.get<bool>()) || (v.is_number() && v.get<double>() != 0);
}

constexpr const char* kDeletedInZotero = "It was deleted in Zotero.";

// Zotero's name of a file's reading position (in the user's own settings): lastPageIndex_u_<key>
// in My Library, lastPageIndex_g<groupID>_<key> in a group (zotero/zotero, Zotero.Item._getSettingKey).
std::string positionSetting(int64_t group, const std::string& key) {
    return group == 0 ? "lastPageIndex_u_" + key : "lastPageIndex_g" + std::to_string(group) + "_" + key;
}

bool parsePositionSetting(const std::string& name, int64_t& group, std::string& key) {
    static const std::string user = "lastPageIndex_u_", groupPrefix = "lastPageIndex_g";
    if (name.rfind(user, 0) == 0) {
        group = 0;
        key = name.substr(user.size());
        return !key.empty();
    }
    if (name.rfind(groupPrefix, 0) != 0) return false;
    const size_t sep = name.find('_', groupPrefix.size());
    if (sep == std::string::npos || sep == groupPrefix.size()) return false;
    const std::string id = name.substr(groupPrefix.size(), sep - groupPrefix.size());
    if (id.find_first_not_of("0123456789") != std::string::npos || id.size() > 18) return false;
    group = std::stoll(id);
    key = name.substr(sep + 1);
    return group > 0 && !key.empty();
}
constexpr const char* kNotAllowed = "The app doesn't allow this change.";

}  // namespace

// Zotero's fields for an annotation (an image annotation has no annotationText: Zotero refuses it).
json annotationJson(const AnnotationRecord& a) {
    json tags = json::array();
    for (const auto& t : a.tags) tags.push_back({{"tag", t}});
    json j = {{"itemType", "annotation"},         {"parentItem", a.parentKey},     {"annotationType", a.type},
              {"annotationComment", a.comment},   {"annotationColor", a.color},    {"annotationPageLabel", a.pageLabel},
              {"annotationSortIndex", a.sortIndex}, {"annotationPosition", a.position}, {"tags", tags}};
    if (a.type == "highlight" || a.type == "underline") j["annotationText"] = a.text;
    j["key"] = a.key;  // client-made for new ones, so a lost response can't create a duplicate
    if (a.version > 0) j["version"] = a.version;
    return j;
}

WriteGuard::PluginChanges pluginChangeShapes(Library& lib) {
    return [&lib](const std::string& key) -> std::optional<PluginChangeShape> {
        PluginChangeShape shape;
        for (auto& c : lib.pendingPluginChanges())
            if (c.itemKey == key) shape.pending.push_back(std::move(c));
        for (const auto& m : lib.readMarks())
            if (m.itemKey == key) shape.readMarks.emplace_back(m.tag, m.read);
        if (shape.pending.empty() && shape.readMarks.empty()) return std::nullopt;
        shape.version = lib.objectVersion(key);
        if (auto item = lib.zoteroItem(key)) {  // as Zotero has it, without pending changes
            shape.item = true;
            if (item->version > 0) shape.version = item->version;
            shape.data = item->json;
            shape.collections = item->collections;
        } else if (auto note = lib.zoteroNote(key)) {  // one being deleted too
            shape.note = true;
            if (note->version > 0) shape.version = note->version;
            shape.data = note->json;
            shape.createdBy = note->createdBy;
        }
        return shape;
    };
}

SyncEngine::SyncEngine(ZoteroApi& api, Library& lib, int64_t library) : api_(api), lib_(lib), libId_(library) {}

void SyncEngine::scope() { api_.setLibrary(libId_); }

bool SyncEngine::foreign(const std::string& key) {
    auto in = lib_.libraryOf(key);
    if (!in || *in == libId_) return false;
    log(LogLevel::Warn, "sync: %s is already in library %lld; skipped in library %lld", key.c_str(),
        static_cast<long long>(*in), static_cast<long long>(libId_));
    return true;
}

namespace {
// The progress callback, telling which library it is about.
std::function<void(const SyncProgress&)> labelled(const std::function<void(const SyncProgress&)>& progress, int64_t lib,
                                                  const std::string& name) {
    if (!progress) return [](const SyncProgress&) {};
    return [progress, lib, name](const SyncProgress& p) {
        SyncProgress q = p;
        q.lib = lib;
        q.library = name;
        progress(q);
    };
}
}  // namespace

SyncReport SyncEngine::pull(std::function<void(const SyncProgress&)> progress) {
    SyncReport rep;
    pulled_ = {};
    refetched_.clear();
    annotationEvents_ = true;
    collecting_ = false;
    try {
        scope();
        pullInto(rep, labelled(progress, libId_, libId_ == kMyLibrary ? "" : lib_.libraryName(libId_)));
        // Even a pull that stopped on an error leaves its stored batches behind, and they are not
        // listed again: their changes are told now.
        if (collecting_ && !pulled_.empty()) rep.pluginEvents = plugins::pulledEvents(lib_, pulled_);
    } catch (const DbError&) {
        rep.error = lib_.lastError();
    }
    collecting_ = false;
    pulled_ = {};
    if (rep.error) log(LogLevel::Warn, "sync: pull stopped: %s (%s)", rep.error->message.c_str(), rep.error->details.c_str());
    return rep;
}

void SyncEngine::pullInto(SyncReport& rep, const std::function<void(const SyncProgress&)>& progress) {
    const int64_t from = lib_.libraryVersion(libId_);
    rep.fromVersion = from;
    rep.initial = from == 0;
    // The first full sync tells plugins nothing item by item; with no plugin on, nothing at all.
    collecting_ = from > 0 && (!pluginEventsWanted_ || pluginEventsWanted_());
    UserError err;

    // The first listing fixes the version this pull brings us to. Anything changed later has a
    // higher version and is listed again next time; objects already stored at their listed
    // version are skipped, which is what makes an interrupted first sync resumable.
    // Items and attachments before annotations, so the library is usable before annotations
    // are in. Annotations: all of them with "Keep all highlights offline" (listed since the
    // version the full annotation sync reached), otherwise only changes to tracked books.
    const bool allOffline = lib_.allAnnotationsOffline();
    struct Phase {
        const char* name;
        const char* kind;
        const char* itemType;
        int64_t since;
    };
    std::vector<Phase> phases = {{"collections", "collections", "", from}, {"items", "items", "-annotation", from}};
    if (allOffline) phases.push_back({"annotations", "items", "annotation", lib_.annotationsVersion(libId_)});
    else if (from > 0) phases.push_back({"annotations", "items", "annotation", from});
    // A group already synced asks with If-Modified-Since-Version: an unchanged group costs that one
    // request (a 304), nothing more, unless a catch-up of its own is due. (The groups listing carries
    // each group's metadata version, not its library version, so it can't tell by itself.)
    const bool conditional = libId_ != kMyLibrary && from > 0;
    const std::map<std::string, int64_t> clashes = libId_ == kMyLibrary ? std::map<std::string, int64_t>{}
                                                                        : lib_.clashVersions(libId_);
    for (const Phase& phase : phases) {
        const std::string kind = phase.kind;
        const bool first = &phase == &phases.front();
        auto listing = api_.versions(kind, phase.since, &err, phase.itemType, first && conditional ? from : 0);
        if (!listing) return void(rep.error = err);
        if (listing->notModified) {
            rep.toVersion = from;
            const bool catchUp = lib_.backfillPending(libId_, "notes") || lib_.backfillPending(libId_, "attachmentTitles") ||
                                 !lib_.refetchQueue(libId_).empty() || (allOffline && lib_.annotationsVersion(libId_) < from);
            if (!catchUp) {
                if (lib_.tagsVersion(libId_) == 0) pullTags(rep);  // one-time tag directory catch-up after upgrade
                return;  // nothing changed: no further requests
            }
            // Something of its own to catch up on: the listings as usual (without the condition).
            listing = api_.versions(kind, phase.since, &err, phase.itemType);
            if (!listing) return void(rep.error = err);
        }
        if (kind == "collections") rep.toVersion = listing->libraryVersion;
        std::vector<std::string> changed;
        for (const auto& [key, version] : listing->versions) {
            // An object skipped for a key clash at this version: not fetched again.
            if (auto c = clashes.find(key); c != clashes.end() && c->second >= version) continue;
            if (lib_.objectVersion(key) < version) changed.push_back(key);
        }
        // Annotations that are only being caught up on (the "Keep all highlights offline" setting was
        // just switched on, or its full download is behind) are not news: no events for them.
        annotationEvents_ = !(std::string(phase.name) == "annotations" && allOffline && lib_.annotationsVersion(libId_) < from);
        std::function<bool(const json&)> accept;
        if (std::string(phase.name) == "annotations" && !allOffline)
            accept = [&](const json& obj) {
                const json& d = obj.contains("data") ? obj["data"] : json::object();
                const std::string parent = d.is_object() ? d.value("parentItem", "") : "";
                return lib_.isTracked(parent) || lib_.annotation(obj.value("key", "")).has_value();
            };
        const bool done = fetchAndApply(kind, phase.name, changed, rep, progress, accept);
        annotationEvents_ = true;
        if (!done) return;
    }

    if (lib_.backfillPending(libId_, "notes")) {
        // A database from before notes were kept: its notes' versions are recorded but their
        // content never was. List every note once; the flag clears only when all are in.
        auto listing = api_.versions("items", 0, &err, "note");
        if (!listing) return void(rep.error = err);
        std::vector<std::string> missing;
        for (const auto& [key, version] : listing->versions) {
            auto have = lib_.zoteroNote(key);  // one a plugin is deleting too
            if (!have || have->version < version) missing.push_back(key);
        }
        if (!fetchAndApply("items", "notes", missing, rep, progress)) return;
        lib_.clearBackfill(libId_, "notes");
    }

    if (lib_.backfillPending(libId_, "attachmentTitles")) {
        // A database from before attachment titles were kept: the files of items with more than
        // one are fetched once more, for the titles "Open which file?" names them by.
        if (!fetchAndApply("items", "attachments", lib_.filesOfManyFileItems(libId_), rep, progress)) return;
        lib_.clearBackfill(libId_, "attachmentTitles");
    }

    // Zotero's copies of annotations whose Kindle edits became conflicts; off the queue only once
    // they are in (one deleted on Zotero meanwhile simply doesn't come).
    if (const std::vector<std::string> keys = lib_.refetchQueue(libId_); !keys.empty()) {
        refetched_.insert(keys.begin(), keys.end());
        if (!fetchAndApply("items", "annotations", keys, rep, progress)) return;
        lib_.refetchDone(keys);
    }
    auto gone = api_.deleted(from, &err);
    if (!gone) return void(rep.error = err);
    progress({"deletions", 0, static_cast<int>(gone->items.size() + gone->collections.size())});
    {
        auto tx = lib_.begin();
        // Only this library's objects: a key another library holds is that library's to delete.
        for (const auto& key : gone->items)
            if (!foreign(key)) removeKey(key, rep);
        for (const auto& key : gone->collections)
            if (!foreign(key)) lib_.removeObject("collection", key);
        for (const auto& key : gone->settings)
            if (key == "feeds" && libId_ == kMyLibrary) lib_.setMetaValue(kFeedsMeta, "{}");
        tx.commit();
    }
    progress({"deletions", static_cast<int>(gone->items.size() + gone->collections.size()),
              static_cast<int>(gone->items.size() + gone->collections.size())});
    lib_.setLibraryVersion(libId_, rep.toVersion);
    if (allOffline) lib_.setAnnotationsVersion(libId_, rep.toVersion);
    pullTags(rep);
    if (libId_ == kMyLibrary) pullPositions(rep);  // the user's settings, group files' positions too
}

// Library tag directory (GET /tags): loads every tag in the library (including annotation-only tags
// when annotations aren't pulled locally) without fetching items or annotations. Best-effort so an
// unavailable /tags response never blocks the rest of the sync.
void SyncEngine::pullTags(SyncReport& rep) {
    const int64_t have = lib_.tagsVersion(libId_);
    if (have > 0 && rep.toVersion > 0 && have >= rep.toVersion) return;
    UserError err;
    auto listing = api_.tags(have, &err);
    if (!listing) {
        log(LogLevel::Warn, "sync: tags not fetched: %s", err.details.c_str());
        return;
    }
    const int64_t ver = listing->libraryVersion > 0 ? listing->libraryVersion : rep.toVersion;
    if (!listing->notModified) lib_.replaceLibraryTags(libId_, listing->tags);
    if (ver > 0) lib_.setTagsVersion(libId_, ver);
}

// Reading positions: the settings lastPageIndex_u_<attachmentKey> changed since the last pull, and
// lastPageIndex_g<groupID>_<attachmentKey> for group files (Zotero keeps those in the user's own
// settings too; a file another library holds under that key is left alone).
// Also Zotero's feed subscriptions (setting "feeds"), kept for plugins and never written back. A
// library synced before they were kept lists every setting once (since=0) to pick them up; that
// re-applies no position, as each is applied only when its version is newer.
void SyncEngine::pullPositions(SyncReport& rep) {
    UserError err;
    const bool full = lib_.metaValue(kFeedsMeta).empty();
    auto listing = api_.settings(full ? 0 : lib_.settingsVersion(), &err);
    if (!listing) {  // positions only: the rest of the sync stands; next time
        log(LogLevel::Warn, "sync: reading positions not fetched: %s", err.details.c_str());
        return;
    }
    auto tx = lib_.begin();
    for (const auto& [key, setting] : listing->settings) {
        int64_t group = 0;
        std::string file;
        if (!parsePositionSetting(key, group, file)) continue;
        if (auto in = lib_.libraryOf(file); in && *in != group) continue;
        const auto& [value, version] = setting;
        if (value.is_number() || value.is_string()) lib_.applyRemotePosition(file, value.dump(), version);
    }
    auto feeds = listing->settings.find("feeds");
    if (feeds != listing->settings.end() && feeds->second.first.is_object()) lib_.setMetaValue(kFeedsMeta, feeds->second.first.dump());
    else if (full) lib_.setMetaValue(kFeedsMeta, "{}");  // none: the full listing isn't repeated
    if (listing->libraryVersion > 0) lib_.setSettingsVersion(listing->libraryVersion);
    tx.commit();
}

// The Kindle's reading positions that Zotero doesn't have yet, each against the setting version
// it was based on: one changed elsewhere meanwhile fails the batch (412), and the pull that
// follows turns it into a question for the reader instead of an overwrite.
bool SyncEngine::pushPositions(SyncReport& rep, bool& preconditionFailed) {
    preconditionFailed = false;
    std::vector<ReadingPosition> dirty = sendablePositions();
    for (size_t i = 0; i < dirty.size(); i += kBatch) {
        json body = json::object();
        const size_t end = std::min(dirty.size(), i + kBatch);
        {
            auto tx = lib_.begin();
            for (size_t j = i; j < end; ++j) {
                const int64_t group = lib_.libraryOf(dirty[j].attachmentKey).value_or(kMyLibrary);
                body[positionSetting(group, dirty[j].attachmentKey)] = {{"value", json::parse(dirty[j].local)},
                                                                        {"version", dirty[j].remoteVersion}};
                lib_.markPositionSending(dirty[j].attachmentKey, dirty[j].local);  // its echo isn't news
            }
            tx.commit();
        }
        UserError err;
        auto res = api_.writeSettings(body, &err);
        if (!res) {
            rep.error = err;
            return false;
        }
        if (res->preconditionFailed) {
            preconditionFailed = true;
            return false;
        }
        auto tx = lib_.begin();
        for (size_t j = i; j < end; ++j) lib_.markPositionSent(dirty[j].attachmentKey, dirty[j].local, res->libraryVersion);
        tx.commit();
    }
    return true;
}

bool SyncEngine::fetchAndApply(const std::string& kind, const std::string& phase, const std::vector<std::string>& keys,
                               SyncReport& rep, const std::function<void(const SyncProgress&)>& progress,
                               const std::function<bool(const json&)>& accept) {
    UserError err;
    progress({phase, 0, static_cast<int>(keys.size())});
    for (size_t i = 0; i < keys.size(); i += kBatch) {
        std::vector<std::string> batch(keys.begin() + i, keys.begin() + std::min(keys.size(), i + kBatch));
        auto objects = api_.fetch(kind, batch, &err);
        if (!objects) {
            rep.error = err;
            return false;
        }
        auto tx = lib_.begin();
        for (const auto& obj : *objects) {
            if (accept && !accept(obj)) continue;
            if (kind == "collections") {
                CollectionRecord c = parseCollection(obj);
                if (foreign(c.key)) {
                    lib_.setClashVersion(libId_, c.key, versionOf(obj));
                    continue;
                }
                c.lib = libId_;
                if (trashed(obj)) lib_.removeObject("collection", c.key);
                else lib_.upsertCollection(c);
                lib_.setObjectVersion(obj.value("key", ""), versionOf(obj));
            } else {
                apply(obj, rep);
            }
        }
        tx.commit();
        progress({phase, static_cast<int>(std::min(keys.size(), i + kBatch)), static_cast<int>(keys.size())});
    }
    return true;
}

SyncReport SyncEngine::pullAnnotationsFor(const std::string& attachmentKey,
                                          std::function<void(const SyncProgress&)> progress) {
    SyncReport rep;
    // From the file's own library, whichever library this engine syncs.
    const int64_t own = libId_;
    libId_ = lib_.libraryOf(attachmentKey).value_or(own);
    struct Restore {
        int64_t& id;
        int64_t was;
        ~Restore() { id = was; }
    } restore{libId_, own};
    rep.fromVersion = rep.toVersion = lib_.libraryVersion(libId_);
    progress = labelled(progress, libId_, libId_ == kMyLibrary ? "" : lib_.libraryName(libId_));
    try {
        scope();
        UserError err;
        auto listing = api_.annotationVersions(attachmentKey, 0, &err);
        if (!listing) {
            rep.error = err;
        } else {
            std::vector<std::string> changed;
            const auto clashes = libId_ == kMyLibrary ? std::map<std::string, int64_t>{} : lib_.clashVersions(libId_);
            for (const auto& [key, version] : listing->versions) {
                if (auto c = clashes.find(key); c != clashes.end() && c->second >= version) continue;
                if (lib_.objectVersion(key) < version) changed.push_back(key);
            }
            // Tracked only once complete: regular pulls only bring later changes, so a book
            // tracked after a partial download would stay incomplete for good.
            if (fetchAndApply("items", "annotations", changed, rep, progress ? progress : [](const SyncProgress&) {}))
                lib_.trackAttachment(attachmentKey);
        }
    } catch (const DbError&) {
        rep.error = lib_.lastError();
    }
    if (rep.error) log(LogLevel::Warn, "sync: annotations for %s: %s", attachmentKey.c_str(), rep.error->message.c_str());
    return rep;
}

void SyncEngine::setAllHighlightsOffline(bool on) {
    auto tx = lib_.begin();
    lib_.setAllAnnotationsOffline(on);
    if (!on) lib_.dropUntrackedAnnotations();
    tx.commit();
}

void SyncEngine::apply(const json& obj, SyncReport& rep) {
    const ObjectKind kind = kindOf(obj);
    const std::string key = obj.value("key", "");
    const int64_t version = versionOf(obj);
    if (key.empty()) return;
    if (foreign(key)) {  // remembered at this version, so it isn't fetched again every sync
        lib_.setClashVersion(libId_, key, version);
        return;
    }
    if (trashed(obj)) {
        removeKey(key, rep);
        lib_.setObjectVersion(key, version);
        return;
    }
    switch (kind) {
        case ObjectKind::Item: {
            const bool known = lib_.objectVersion(key) > 0;
            const bool wasRead = collecting_ && known && lib_.isRead(key);
            ItemRecord item = parseItem(obj);
            item.lib = libId_;
            lib_.upsertItem(item);
            ++(known ? rep.itemsUpdated : rep.itemsAdded);
            if (collecting_ && known) {
                const bool nowRead = lib_.isRead(key);
                if (nowRead != wasRead) pulled_.itemRead(key, nowRead);
            }
            break;
        }
        case ObjectKind::Attachment: {
            if (auto pending = lib_.pendingAttachmentTrash(key)) {
                if (version > pending->version) lib_.updateAttachmentTrashVersion(key, version);
                break;  // keep hidden locally until our Trash PATCH finishes pushing
            }
            AttachmentRecord incoming = parseAttachment(obj);
            incoming.lib = libId_;
            if (auto old = lib_.attachment(key)) {
                const bool preserveLocalScribble =
                    incoming.filename == kScribblesFilename && incoming.md5.empty() && !old->md5.empty();
                if (old->md5 == incoming.md5 || preserveLocalScribble) {
                    incoming.localPath = old->localPath;
                    incoming.state = old->state;
                    if (preserveLocalScribble) incoming.md5 = old->md5;
                } else {
                    if (!old->localPath.empty()) lib_.removeDownload(key);  // don't orphan replaced files on disk
                    if (incoming.filename == kScribblesFilename) lib_.invalidateCleanScribble(key);
                    if (!old->md5.empty()) {
                        // The file was replaced: positions are never carried over automatically.
                        rep.conflicts += conflictUnsynced(key);
                    }
                }
            }
            lib_.upsertAttachment(incoming);
            if (incoming.parentKey.empty() && !isScribblesAttachmentObj(incoming, obj)) {
                // A file without a parent item is a top-level entry in Zotero: list and index it.
                // Top-level Scribbles.pdf attachments (linked to standalone PDFs via dc:relation)
                // stay in `attachments` only so they never clutter the Kindle library list.
                const bool known = lib_.objectVersion(key) > 0;
                ItemRecord entry = parseItem(obj);
                entry.lib = libId_;
                lib_.upsertItem(entry);
                ++(known ? rep.itemsUpdated : rep.itemsAdded);
            }
            break;
        }
        case ObjectKind::Annotation: {
            AnnotationRecord incoming = parseAnnotation(obj);
            incoming.lib = libId_;
            // On a web snapshot: not kept (Zotero places these with CSS selectors, which the Kindle
            // doesn't read); its version is, so it isn't fetched again.
            if (auto att = lib_.attachment(incoming.parentKey); att && isWebSnapshot(att->contentType)) break;
            if (auto local = lib_.annotation(key)) {
                incoming.createdHere = local->createdHere;
                if (local->deletedHere && local->createdHere && local->version == 0) {
                    // Our own upload, landed although its answer was lost, and deleted here since:
                    // keep the deletion, now against the server's version.
                    AnnotationRecord gone = *local;
                    gone.version = version;
                    lib_.upsertAnnotation(gone);
                    break;
                }
                if (local->deletedHere && version <= local->version) break;  // our DELETE is still to be sent
                // (a newer server version over a tombstone: edited on the desktop, so the Kindle
                // deletion is dropped and the annotation comes back with that edit — below)
                if (local->deletedHere) {
                    lib_.upsertAnnotation(incoming);
                    ++rep.annotations;
                    if (collecting_ && annotationEvents_) pulled_.annotationCreated(key);  // it was hidden here, and is back
                    break;
                }
                if (local->createdHere && local->dirty && local->version == 0) {
                    // Our own upload landed although its answer was lost: it is not a conflict.
                    if (sameContent(*local, incoming)) {
                        lib_.upsertAnnotation(incoming);
                    } else {  // edited again since: keep the edit, now based on the server version
                        AnnotationRecord mine = *local;
                        mine.version = version;
                        lib_.upsertAnnotation(mine);
                    }
                    ++rep.annotations;
                    break;
                }
                if (local->dirty && version > local->version && sameContent(*local, incoming)) {
                    // Our edit landed although its answer was lost (or both sides made the same
                    // change): Zotero's copy is ours already, nothing to keep or send.
                } else if (local->dirty && version > local->version) {
                    // Edited on both sides: Zotero's version wins, the Kindle edit is kept as a conflict.
                    AnnotationRecord mine = *local;
                    mine.key = newLocalKey();
                    mine.version = 0;
                    mine.dirty = false;
                    mine.conflict = true;
                    mine.createdHere = true;
                    mine.conflictOf = key;
                    lib_.upsertAnnotation(mine);
                    ++rep.conflicts;
                } else if (local->dirty) {
                    break;  // our unsent edit is newer than what the server listed
                }
            }
            const std::optional<AnnotationRecord> before = lib_.annotation(key);
            lib_.upsertAnnotation(incoming);
            ++rep.annotations;
            // Told to plugins: new here, or different from what plugins last saw. Not Zotero's copy
            // fetched again after a replaced file (they knew it), nor one listed again unchanged.
            if (collecting_ && annotationEvents_ && incoming.conflictOf.empty() && !incoming.conflict) {
                if (!before) {
                    if (!refetched_.count(key)) pulled_.annotationCreated(key);
                } else if (!sameContent(*before, incoming) || before->pageLabel != incoming.pageLabel) {
                    pulled_.annotationChanged(key);
                }
            }
            break;
        }
        case ObjectKind::Note: {
            NoteRecord n = parseNote(obj);
            n.lib = libId_;
            lib_.upsertNote(n);
            break;
        }
        case ObjectKind::Other:
            break;
    }
    lib_.setObjectVersion(key, version);
}

int SyncEngine::conflictUnsynced(const std::string& attachmentKey, bool refetch) {
    int n = 0;
    for (auto a : lib_.annotationsFor(attachmentKey)) {
        if (!a.dirty || a.conflict) continue;
        if (a.version > 0) {
            // An edit of an annotation that is on Zotero: the edit becomes a conflict copy of its
            // own, and Zotero's copy is downloaded again at the end of the pull.
            AnnotationRecord mine = a;
            mine.key = newLocalKey();
            mine.version = 0;
            mine.dirty = false;
            mine.conflict = true;
            mine.createdHere = true;
            mine.conflictOf = a.key;
            lib_.upsertAnnotation(mine);
            lib_.removeObject("annotation", a.key);
            lib_.setObjectVersion(a.key, 0);
            if (refetch) lib_.queueRefetch(a.key, libId_);
        } else {
            a.dirty = false;
            a.conflict = true;
            lib_.upsertAnnotation(a);
        }
        ++n;
    }
    return n;
}

void SyncEngine::removeKey(const std::string& key, SyncReport& rep) {
    lib_.clearAttachmentTrash(key);
    if (auto a = lib_.annotation(key)) {
        if (a->deletedHere) {
            lib_.removeObject("annotation", key);  // deleted on both sides
        } else if (a->dirty) {
            // Deleted on the desktop, edited here: the deletion stands on the server; the Kindle
            // edit stays as a local conflict under a key of its own, so the server's key coming
            // back (restored from the trash) can't overwrite it.
            AnnotationRecord mine = *a;
            mine.key = newLocalKey();
            mine.dirty = false;
            mine.conflict = true;
            mine.createdHere = true;
            mine.version = 0;
            mine.conflictOf = key;
            if (collecting_) pulled_.annotationRemoved(plugins::annotationRef(lib_, *a));
            lib_.removeObject("annotation", key);
            lib_.upsertAnnotation(mine);
            ++rep.conflicts;
        } else if (!a->conflict) {
            if (collecting_) pulled_.annotationRemoved(plugins::annotationRef(lib_, *a));
            lib_.removeObject("annotation", key);
        }
        return;
    }
    if (auto att = lib_.attachment(key)) {
        rep.conflicts += conflictUnsynced(key, false);  // the file is gone from Zotero, and its annotations with it
        for (const auto& a : lib_.annotationsFor(key))
            if (!a.conflict) {
                if (collecting_) pulled_.annotationRemoved(plugins::annotationRef(lib_, a));
                lib_.removeObject("annotation", a.key);
            }
        for (const auto& a : lib_.pendingDeletions())  // Zotero deleted them with the file
            if (a.parentKey == key) lib_.removeObject("annotation", a.key);
        lib_.onRemoteAttachmentRemoved(key);
        lib_.removeObject("attachment", key);
        if (att->parentKey.empty()) {  // a standalone file's list entry
            lib_.removeObject("item", key);
            ++rep.itemsRemoved;
        }
        return;
    }
    lib_.refetchDone({key});  // an annotation still to come again, deleted on Zotero meanwhile
    const bool known = lib_.objectVersion(key) > 0;
    if (lib_.zoteroNote(key)) lib_.removeObject("note", key);  // also one a plugin is deleting
    if (known) ++rep.itemsRemoved;  // notes count too; they share the key space
    lib_.removeObject("item", key);
}

SyncReport SyncEngine::push(bool includeScribbles) {
    SyncReport rep;
    rep.fromVersion = lib_.libraryVersion(libId_);
    try {
        scope();
        if (libId_ != kMyLibrary && !lib_.libraryEditable(libId_)) {
            // A read-only (switched-off, gone) group: nothing goes out. Read marks stay on the
            // Kindle; plugin changes (queued while it was editable) can't be made. The sync refuses
            // those for every such group before it pushes (Library::refuseUnsendablePluginChanges).
            rep.pluginRefused += lib_.refuseUnsendablePluginChanges();
            rep.toVersion = rep.fromVersion;
            return rep;
        }
        bool precondition = false;
        if (!pushOnce(rep, precondition) && precondition && !rep.error) {
            // The library changed on the server: pull first, then send our changes again.
            SyncReport pulled = pull(nullptr);
            rep.conflicts += pulled.conflicts;
            rep.pluginEvents.insert(rep.pluginEvents.end(), pulled.pluginEvents.begin(), pulled.pluginEvents.end());
            if (pulled.error) rep.error = pulled.error;
            else if (!pushOnce(rep, precondition) && precondition)
                rep.error = UserError{ErrorKind::Other, "Zotero kept changing during the upload. Try again.", "HTTP 412 twice"};
        }
        // Read marks, on their own too: each item against its own version.
        if (!rep.error) pushReadMarks(rep);
        // Plugin changes, after the Kindle's own: each refused one on its own.
        if (!rep.error) pushPluginChanges(rep);
        // Read marks of items a plugin has just created in Zotero.
        if (!rep.error && rep.pluginSent > 0 && !lib_.readMarks(libId_).empty()) pushReadMarks(rep);
        // User-initiated attachment deletions (moved to Zotero Trash).
        if (!rep.error) pushAttachmentTrashes(rep);
        // Scribbles.pdf scratchpad notebooks: create attachment if new, then upload vector PDF.
        if (!rep.error && includeScribbles) pushScribbles(rep);
        // Reading positions, on their own: a refused one never holds annotations back.
        if (!rep.error && !pushPositions(rep, precondition) && precondition && !rep.error) {
            SyncReport pulled = pull(nullptr);  // the computer moved: the reader will ask
            rep.pluginEvents.insert(rep.pluginEvents.end(), pulled.pluginEvents.begin(), pulled.pluginEvents.end());
            if (pulled.error) rep.error = pulled.error;
            else if (!pushPositions(rep, precondition) && precondition)
                log(LogLevel::Warn, "sync: reading positions refused twice; next time");
        }
    } catch (const DbError&) {
        rep.error = lib_.lastError();
    }
    rep.toVersion = lib_.libraryVersion(libId_);
    if (rep.error) log(LogLevel::Warn, "sync: push stopped: %s (%s)", rep.error->message.c_str(), rep.error->details.c_str());
    return rep;
}

int SyncEngine::pendingChanges(bool includeScribbles) {
    if (libId_ != kMyLibrary && !lib_.libraryEditable(libId_)) return 0;  // a read-only group's stay here
    int n = 0;
    for (const auto& a : lib_.pendingDeletions(libId_)) n += lib_.annotationEditable(a);  // as pushDeletions sends them
    for (const auto& a : lib_.dirtyAnnotations(libId_)) n += !a.conflict && !a.localOnly && lib_.annotationEditable(a);
    const int scribbles = includeScribbles ? static_cast<int>(lib_.dirtyScribbles(libId_).size()) : 0;
    return n + static_cast<int>(sendablePositions().size() + lib_.readMarks(libId_).size() +
                                lib_.pendingPluginChanges("", libId_).size() + lib_.pendingAttachmentTrashes(libId_).size()) +
           scribbles;
}

// Each mark adds the read tag to its item or takes it off, sending the item's whole tag list
// (Zotero replaces it) against the item's version, so a tag changed on the desktop meanwhile is
// never lost: on a 412 the item is fetched again and the change made once more on Zotero's copy.
bool SyncEngine::pushReadMarks(SyncReport& rep) {
    for (const ReadMark& mark : lib_.readMarks(libId_)) {
        for (int attempt = 0;; ++attempt) {
            auto item = lib_.zoteroItem(mark.itemKey);  // a plugin's pending changes aren't sent here
            if (!item) {  // gone from Zotero: nothing to tag
                lib_.clearReadMark(mark);
                break;
            }
            if (item->version <= 0) break;  // a plugin's new item, not in Zotero yet: next time
            json data = json::parse(item->json, nullptr, false);
            if (!data.is_object()) data = json::object();
            json tags = data.contains("tags") && data["tags"].is_array() ? data["tags"] : json::array();
            json next = json::array();
            bool has = false;
            for (const auto& t : tags) {
                const bool same = t.is_object() && t.value("tag", "") == mark.tag;
                has = has || same;
                if (!same) next.push_back(t);
            }
            if (has == mark.read) {  // already so (marked on the desktop too)
                lib_.clearReadMark(mark);
                break;
            }
            if (mark.read) next.push_back({{"tag", mark.tag}});
            UserError err;
            auto res = api_.patchItem(mark.itemKey, {{"tags", next}}, item->version, &err);
            if (!res && err.kind == ErrorKind::Blocked) {  // this mark's own failure: the others still go
                log(LogLevel::Warn, "sync: read tag of %s blocked by the write guard; next time", mark.itemKey.c_str());
                break;
            }
            if (!res) {
                rep.error = err;
                return false;
            }
            if (!res->failed.empty()) {
                // What was sent is refused (400/413), and would be again: the mark goes, so the
                // item reads as Zotero has it, and the other marks and later pushes still go. The
                // user hears why (a notice, not an error).
                log(LogLevel::Warn, "sync: read tag of %s refused by Zotero (%s); mark dropped", mark.itemKey.c_str(),
                    res->failed.begin()->second.c_str());
                rep.notices.push_back("Zotero refused the read tag on \u201c" + shortTitle(item->title) +
                                      "\u201d: " + res->failed.begin()->second);
                lib_.clearReadMark(mark);
                break;
            }
            if (res->gone) {  // deleted in Zotero meanwhile: the next pull removes it here too
                lib_.clearReadMark(mark);
                break;
            }
            if (res->preconditionFailed) {
                if (attempt > 0) {
                    log(LogLevel::Warn, "sync: read tag of %s refused twice; next time", mark.itemKey.c_str());
                    break;
                }
                UserError err2;
                auto objects = api_.fetch("items", {mark.itemKey}, &err2);
                if (!objects) {
                    rep.error = err2;
                    return false;
                }
                auto tx = lib_.begin();
                for (const auto& obj : *objects) apply(obj, rep);
                tx.commit();
                continue;
            }
            data["tags"] = next;
            item->json = data.dump();
            item->tags.clear();
            for (const auto& t : next) item->tags.push_back(t.value("tag", ""));
            item->version = res->libraryVersion;
            auto tx = lib_.begin();
            lib_.upsertItem(*item);
            lib_.setObjectVersion(mark.itemKey, res->libraryVersion);
            lib_.clearReadMark(mark);
            tx.commit();
            ++rep.itemsUpdated;
            break;
        }
    }
    return true;
}

// Plugin changes in dependency order. New items go first (≤50 per POST, against the library
// version), then new notes (one may go on an item made just before), then each edit on its own
// against its object's version. A change waiting on one not sent yet waits for the next sync.
bool SyncEngine::pushPluginChanges(SyncReport& rep) {
    using K = PluginChange::Kind;
    using S = PluginChange::State;
    const std::vector<PluginChange> initial = lib_.pendingPluginChanges("", libId_);
    if (initial.empty()) return true;
    auto ready = [&](const PluginChange& c) {  // what it targets is in Zotero (or never will be)
        if (c.dependsOn.empty()) return true;
        auto d = lib_.pluginChange(c.dependsOn);
        return !d || d->state != S::Pending;
    };
    auto creates = [&](K kind) {
        std::vector<PluginChange> out;
        for (auto& c : lib_.pendingPluginChanges("", libId_))
            if (c.kind == kind && ready(c)) out.push_back(std::move(c));
        return out;
    };
    bool ok = true;
    for (K kind : {K::CreateItem, K::AddNote}) {
        bool precondition = false;
        if (!pushPluginCreates(rep, creates(kind), precondition)) {
            ok = false;
            break;
        }
        if (!precondition) continue;
        // The library changed on the server since our version: pull, then once more.
        SyncReport pulled = pull(nullptr);
        rep.conflicts += pulled.conflicts;
        rep.pluginEvents.insert(rep.pluginEvents.end(), pulled.pluginEvents.begin(), pulled.pluginEvents.end());
        if (pulled.error) {
            rep.error = pulled.error;
            ok = false;
            break;
        }
        if (!pushPluginCreates(rep, creates(kind), precondition)) {
            ok = false;
            break;
        }
        if (precondition) log(LogLevel::Warn, "sync: plugin changes: Zotero kept changing (412 twice); next time");
    }
    if (ok)
        for (const auto& c : lib_.pendingPluginChanges("", libId_)) {
            if (c.kind == K::CreateItem || c.kind == K::AddNote || !ready(c)) continue;
            auto now = lib_.pluginChange(c.id);  // an earlier one may have ended it (its item went)
            if (!now || now->state != S::Pending) continue;
            if (!pushPluginEdit(rep, *now)) {
                ok = false;
                break;
            }
        }
    for (const auto& c : initial) {
        auto now = lib_.pluginChange(c.id);
        if (now && now->state == S::Sent) ++rep.pluginSent;
        if (now && now->state == S::Refused) ++rep.pluginRefused;
    }
    log(LogLevel::Info, "sync: plugin changes: %d sent, %d refused, %d waiting", rep.pluginSent, rep.pluginRefused,
        static_cast<int>(lib_.pendingPluginChanges("", libId_).size()));
    return ok;
}

// New items or notes, under the keys they have here (made here, like the Kindle's annotations: a
// lost answer can't make a second copy). False only if the connection failed.
bool SyncEngine::pushPluginCreates(SyncReport& rep, std::vector<PluginChange> changes, bool& preconditionFailed) {
    using K = PluginChange::Kind;
    preconditionFailed = false;
    std::vector<PluginChange> toSend;
    std::vector<json> objects;
    {
        auto tx = lib_.begin();
        for (const auto& c : changes) {
            if (lib_.objectVersion(c.itemKey) > 0) {  // in Zotero already: an earlier answer was lost
                lib_.markPluginChange(c.id, PluginChange::State::Sent, "", nowMs());
                continue;
            }
            std::string data;
            if (c.kind == K::CreateItem) {
                if (auto item = lib_.zoteroItem(c.itemKey)) data = item->json;
            } else if (auto note = lib_.zoteroNote(c.itemKey)) {
                data = note->json;
            }
            json obj = json::parse(data, nullptr, false);
            if (!obj.is_object()) {
                lib_.markPluginChange(c.id, PluginChange::State::Refused, "It is not in the library any more.");
                continue;
            }
            obj["key"] = c.itemKey;
            obj["version"] = 0;  // new: Zotero refuses it (412) if the key exists, never overwrites
            toSend.push_back(c);
            objects.push_back(std::move(obj));
        }
        tx.commit();
    }
    // One request per batch; if the guard refuses a batch, each of its objects is tried alone, so
    // a wrong one is refused without holding the others back.
    std::function<bool(size_t, size_t)> send = [&](size_t from, size_t to) -> bool {
        json batch = json::array();
        for (size_t j = from; j < to; ++j) batch.push_back(objects[j]);
        UserError err;
        auto res = api_.createItems(batch, lib_.libraryVersion(libId_), &err);
        if (!res && err.kind == ErrorKind::Blocked) {
            if (to - from > 1) {
                for (size_t j = from; j < to; ++j)
                    if (!send(j, j + 1)) return false;
                return true;
            }
            lib_.markPluginChange(toSend[from].id, PluginChange::State::Refused, kNotAllowed);
            return true;
        }
        if (!res) {
            rep.error = err;
            return false;
        }
        if (res->preconditionFailed) {
            preconditionFailed = true;
            return true;
        }
        // Resolved by asking Zotero what it has under the key: an object refused as already there
        // (412: an earlier send landed), answered "unchanged", or a success without its copy.
        std::vector<size_t> lookUp;
        {
            auto tx = lib_.begin();
            std::set<size_t> answered;
            for (const auto& [index, key] : res->successKeys) {
                if (index < 0 || static_cast<size_t>(index) >= to - from) continue;
                answered.insert(index);
                const PluginChange& c = toSend[from + index];
                auto it = res->successful.find(index);
                if (it == res->successful.end() || it->second.value("key", "") != c.itemKey) {
                    lookUp.push_back(from + index);
                    continue;
                }
                apply(it->second, rep);  // Zotero's copy, at its version
                lib_.markPluginChange(c.id, PluginChange::State::Sent, "", nowMs());
            }
            lib_.setLibraryVersion(libId_, res->libraryVersion);  // our write was the only change since (else 412)
            for (const auto& [index, message] : res->failed) {
                if (index < 0 || static_cast<size_t>(index) >= to - from) continue;
                answered.insert(index);
                const PluginChange& c = toSend[from + index];
                auto code = res->failedCodes.find(index);
                if (code != res->failedCodes.end() && (code->second == 412 || code->second == 428)) {
                    lookUp.push_back(from + index);
                    continue;
                }
                lib_.markPluginChange(c.id, PluginChange::State::Refused, message);
            }
            for (size_t j = 0; j < to - from; ++j)
                if (!answered.count(j)) lookUp.push_back(from + j);  // "unchanged"
            tx.commit();
        }
        if (!lookUp.empty()) {
            std::vector<std::string> keys;
            for (size_t j : lookUp) keys.push_back(toSend[j].itemKey);
            UserError err2;
            auto there = api_.fetch("items", keys, &err2);
            if (!there) {
                rep.error = err2;
                return false;
            }
            auto tx = lib_.begin();
            for (const auto& obj : *there) {
                const std::string key = obj.value("key", "");
                for (size_t j : lookUp) {
                    if (toSend[j].itemKey != key) continue;
                    // Ours (sent before, its answer lost) unless it looks like something else.
                    const json& d = obj.contains("data") && obj["data"].is_object() ? obj["data"] : json::object();
                    const json& mine = objects[j];
                    const char* field = mine.value("itemType", "") == "note" ? "note" : "title";
                    if (d.value("itemType", "") != mine.value("itemType", "") || d.value(field, "") != mine.value(field, ""))
                        log(LogLevel::Warn, "sync: plugin change %s: what Zotero has under %s (%s) is not what was sent",
                            toSend[j].id.c_str(), key.c_str(), d.value("itemType", "").c_str());
                    apply(obj, rep);
                    lib_.markPluginChange(toSend[j].id, PluginChange::State::Sent, "", nowMs());
                }
            }
            tx.commit();  // one not there: left pending, tried again next time
        }
        return true;
    };
    for (size_t i = 0; i < objects.size() && !preconditionFailed; i += kBatch)
        if (!send(i, std::min(objects.size(), i + kBatch))) return false;
    return true;
}

// One tag, collection, trash or note deletion, against its object's version; made again on
// Zotero's fresh copy after a 412, once. False only if the connection failed.
bool SyncEngine::pushPluginEdit(SyncReport& rep, const PluginChange& c) {
    using K = PluginChange::Kind;
    using S = PluginChange::State;
    auto end = [&](S state, const std::string& message) {
        lib_.markPluginChange(c.id, state, message, state == S::Sent ? nowMs() : 0);
        return true;
    };
    for (int attempt = 0;; ++attempt) {
        std::optional<ItemRecord> item;
        json data, body;
        std::optional<WriteResult> res;
        UserError err;
        if (c.kind == K::DeleteNote) {
            auto note = lib_.zoteroNote(c.itemKey);
            if (!note) return end(S::Sent, "");  // gone already: what was asked
            // Only a note the same plugin added (the guard checks it too).
            if (note->createdBy.empty() || note->createdBy != c.pluginId)
                return end(S::Refused, "Only a note the plugin added can be deleted.");
            const int64_t version = note->version > 0 ? note->version : lib_.objectVersion(c.itemKey);
            if (version <= 0) return true;  // not in Zotero yet: next time
            res = api_.deleteItem(c.itemKey, version, &err);
        } else {
            item = lib_.zoteroItem(c.itemKey);  // Zotero's copy, without pending changes
            if (!item) return end(S::Refused, kDeletedInZotero);
            if (item->version <= 0) return true;  // not in Zotero yet: next time
            data = json::parse(item->json, nullptr, false);
            if (!data.is_object()) data = json::object();
            // The lists the guard checks against, should the data lack them.
            if (!data.contains("collections") || !data["collections"].is_array()) data["collections"] = item->collections;
            if (!data.contains("tags") || !data["tags"].is_array()) {
                data["tags"] = json::array();
                for (const auto& t : item->tags) data["tags"].push_back({{"tag", t}});
            }
            bool already = false;
            switch (c.kind) {
                case K::Trash:
                    already = deletedIn(data);
                    body = {{"deleted", 1}};
                    break;
                case K::AddTag:
                case K::RemoveTag: {
                    const bool add = c.kind == K::AddTag;
                    json next = json::array();
                    bool has = false;
                    if (data.contains("tags") && data["tags"].is_array())
                        for (const auto& t : data["tags"]) {
                            const bool same = t.is_object() && t.value("tag", "") == c.value;
                            has = has || same;
                            if (!same) next.push_back(t);
                        }
                    already = has == add;
                    if (add) next.push_back({{"tag", c.value}});
                    body = {{"tags", next}};
                    break;
                }
                default: {  // a collection
                    const bool add = c.kind == K::AddToCollection;
                    json next = json::array();
                    bool has = false;
                    if (data.contains("collections") && data["collections"].is_array())
                        for (const auto& k : data["collections"]) {
                            const bool same = k.is_string() && k.get<std::string>() == c.value;
                            has = has || same;
                            if (!same) next.push_back(k);
                        }
                    already = has == add;
                    if (add) next.push_back(c.value);
                    body = {{"collections", next}};
                    break;
                }
            }
            if (already) return end(S::Sent, "");  // so in Zotero already: nothing to send
            res = api_.patchItem(c.itemKey, body, item->version, &err);
        }
        if (!res && err.kind == ErrorKind::Blocked) return end(S::Refused, kNotAllowed);
        if (!res) {
            rep.error = err;
            return false;
        }
        // Gone from Zotero: a deletion asked for has happened; anything else can't be made.
        const bool removal = c.kind == K::DeleteNote || c.kind == K::Trash;
        if (res->gone) return removal ? end(S::Sent, "") : end(S::Refused, kDeletedInZotero);
        if (!res->failed.empty()) return end(S::Refused, res->failed.begin()->second);
        if (res->preconditionFailed) {
            if (attempt > 0) {
                log(LogLevel::Warn, "sync: plugin change %s on %s refused twice (412); next time", c.id.c_str(),
                    c.itemKey.c_str());
                lib_.markPluginChange(c.id, S::Pending, "Changed in Zotero meanwhile; it will be sent at the next sync.");
                return true;
            }
            UserError err2;
            auto objects = api_.fetch("items", {c.itemKey}, &err2);
            if (!objects) {
                rep.error = err2;
                return false;
            }
            if (objects->empty()) return removal ? end(S::Sent, "") : end(S::Refused, kDeletedInZotero);
            auto tx = lib_.begin();
            for (const auto& obj : *objects) {
                // Trashed in Zotero already: what the change asked for.
                if (c.kind == K::Trash && trashed(obj)) lib_.markPluginChange(c.id, S::Sent, "", nowMs());
                apply(obj, rep);
            }
            tx.commit();
            auto now = lib_.pluginChange(c.id);
            if (!now || now->state != S::Pending) return true;
            continue;
        }
        auto tx = lib_.begin();
        if (c.kind != K::DeleteNote && c.kind != K::Trash) {
            // Zotero's copy is the one sent now (its version: the library's after our write).
            for (const auto& [field, value] : body.items()) data[field] = value;
            item->json = data.dump();
            item->collections.clear();
            for (const auto& k : data["collections"])
                if (k.is_string()) item->collections.push_back(k.get<std::string>());
            item->tags.clear();
            for (const auto& t : data["tags"])
                if (t.is_object()) item->tags.push_back(t.value("tag", ""));
            item->version = res->libraryVersion;
            lib_.upsertItem(*item);
        }
        lib_.setObjectVersion(c.itemKey, res->libraryVersion);
        lib_.markPluginChange(c.id, S::Sent, "", nowMs());  // a trashed item or deleted note goes here too
        tx.commit();
        return true;
    }
}

// Reading positions to send: of the library's files, and well-formed. They are the user's own
// settings, so My Library's engine sends them all (group files' too); a group's sends none.
std::vector<ReadingPosition> SyncEngine::sendablePositions() {
    std::vector<ReadingPosition> out;
    if (libId_ != kMyLibrary) return out;
    for (auto& p : lib_.dirtyPositions())
        if (lib_.attachment(p.attachmentKey) && !json::parse(p.local, nullptr, false).is_discarded())
            out.push_back(std::move(p));
    return out;
}

// Sends the Kindle's deletions, then every unsent creation and edit (conflict copies and
// annotations that can't be placed exactly stay local). False if a batch hit a 412 or failed.
bool SyncEngine::pushOnce(SyncReport& rep, bool& preconditionFailed) {
    preconditionFailed = false;
    if (!pushDeletions(rep, preconditionFailed)) return false;
    std::vector<AnnotationRecord> pending;
    for (auto& a : lib_.dirtyAnnotations(libId_)) {
        if (a.conflict || a.localOnly) continue;
        if (!lib_.annotationEditable(a)) {  // another member's: never sent from here
            log(LogLevel::Warn, "sync: %s is another member's annotation; not sent", a.key.c_str());
            continue;
        }
        pending.push_back(std::move(a));
    }
    {
        // New annotations are sent with a key made here (committed before sending), so if the
        // answer is lost, the next pull recognises the object as our own write.
        auto tx = lib_.begin();
        for (auto& a : pending) {
            if (a.version > 0 || isZoteroKey(a.key)) continue;
            lib_.removeObject("annotation", a.key);
            a.key = newLocalKey();
            lib_.upsertAnnotation(a);
        }
        std::vector<std::string> sent;
        for (const auto& a : pending)
            if (a.version == 0) sent.push_back(a.key);
        lib_.markUploadSent(sent);  // from here Zotero may have them, answer or not
        tx.commit();
    }
    for (size_t i = 0; i < pending.size(); i += kBatch) {
        const size_t end = std::min(pending.size(), i + kBatch);
        json batch = json::array();
        for (size_t j = i; j < end; ++j) batch.push_back(annotationJson(pending[j]));
        UserError err;
        auto res = api_.createItems(batch, lib_.libraryVersion(libId_), &err);
        if (!res) {
            rep.error = err;
            return false;
        }
        if (res->preconditionFailed) {
            preconditionFailed = true;
            return false;
        }
        auto tx = lib_.begin();
        auto markUploaded = [&](int index, const std::string& key, bool updateVersion) {
            if (index < 0 || static_cast<size_t>(index) >= end - i) return;
            const AnnotationRecord& sent = pending[i + index];
            // The reader may have changed or deleted it while the upload was on its way (its
            // own connection): only what was sent is marked sent.
            auto now = lib_.annotation(sent.key);
            if (sent.key != key) lib_.removeObject("annotation", sent.key);
            AnnotationRecord a = now ? *now : sent;
            a.key = key;
            if (updateVersion && res->libraryVersion > 0) a.version = res->libraryVersion;
            if (!now) {
                a.deletedHere = a.dirty = true;  // deleted meanwhile: it exists on Zotero now, so send a DELETE
            } else {
                a.dirty = a.deletedHere || !sameContent(*now, sent);
            }
            lib_.upsertAnnotation(a);
            if (updateVersion && res->libraryVersion > 0) lib_.setObjectVersion(key, res->libraryVersion);
            ++rep.annotations;
        };
        for (const auto& [index, key] : res->successKeys) markUploaded(index, key, true);
        for (const auto& [index, key] : res->unchangedKeys) markUploaded(index, key, false);
        // Our write was the only change since the version we sent (otherwise: 412).
        if (res->libraryVersion > 0) lib_.setLibraryVersion(libId_, res->libraryVersion);
        // Objects Zotero refused: a 412 means it changed there — fetch it, so the usual rule
        // (Zotero's copy wins, ours becomes a conflict) applies; anything else would fail
        // forever, so it stays on the Kindle only, with the reason in the report.
        std::vector<std::string> changedThere;
        std::string refusal;
        for (const auto& [index, message] : res->failed) {
            if (index < 0 || static_cast<size_t>(index) >= end - i) continue;
            const AnnotationRecord& sent = pending[i + index];
            auto code = res->failedCodes.find(index);
            if (code != res->failedCodes.end() && code->second == 412) {
                changedThere.push_back(sent.key);
                continue;
            }
            if (auto now = lib_.annotation(sent.key)) {
                now->localOnly = true;
                lib_.upsertAnnotation(*now);
            }
            if (refusal.empty()) refusal = message;
        }
        tx.commit();
        if (!changedThere.empty()) {
            UserError err2;
            auto objects = api_.fetch("items", changedThere, &err2);
            if (!objects) {
                rep.error = err2;
                return false;
            }
            auto tx2 = lib_.begin();
            for (const auto& obj : *objects) apply(obj, rep);
            tx2.commit();
        }
        if (!refusal.empty()) {
            rep.error = UserError{ErrorKind::Other, "Zotero refused an annotation; it is kept on the Kindle only.", refusal};
            return false;
        }
    }
    return true;
}

bool SyncEngine::pushDeletions(SyncReport& rep, bool& preconditionFailed) {
    std::vector<std::string> keys;
    for (const auto& a : lib_.pendingDeletions(libId_))
        if (lib_.annotationEditable(a)) keys.push_back(a.key);  // another member's: never deleted from here
    for (size_t i = 0; i < keys.size(); i += kBatch) {
        std::vector<std::string> batch(keys.begin() + i, keys.begin() + std::min(keys.size(), i + kBatch));
        UserError err;
        auto res = api_.deleteItems(batch, lib_.libraryVersion(libId_), &err);
        if (!res) {
            rep.error = err;
            return false;
        }
        if (res->preconditionFailed) {
            preconditionFailed = true;
            return false;
        }
        auto tx = lib_.begin();
        for (const auto& k : batch) {
            lib_.removeObject("annotation", k);
            lib_.setObjectVersion(k, res->libraryVersion);
            ++rep.annotations;
        }
        lib_.setLibraryVersion(libId_, res->libraryVersion);  // our deletion was the only change since (else 412)
        tx.commit();
    }
    return true;
}

bool SyncEngine::pushAttachmentTrashes(SyncReport& rep) {
    for (PendingAttachmentTrash t : lib_.pendingAttachmentTrashes(libId_)) {
        if (t.version <= 0) {
            lib_.clearAttachmentTrash(t.key);
            continue;
        }
        bool done = false;
        for (int attempt = 0; attempt < 2 && !done; ++attempt) {
            UserError err;
            auto res = api_.patchItem(t.key, {{"deleted", 1}}, t.version, &err);
            if (!res) {
                rep.error = err;
                return false;
            }
            if (res->gone) {
                lib_.clearAttachmentTrash(t.key);
                done = true;
                break;
            }
            if (res->preconditionFailed) {
                if (attempt > 0) {
                    rep.error = UserError{ErrorKind::Other, "Zotero kept changing while deleting the attachment.",
                                          "HTTP 412 twice"};
                    return false;
                }
                UserError fetchErr;
                auto fetched = api_.fetch("items", {t.key}, &fetchErr);
                if (!fetched) {
                    rep.error = fetchErr;
                    return false;
                }
                if (fetched->empty() || trashed((*fetched)[0])) {
                    lib_.clearAttachmentTrash(t.key);
                    done = true;
                    break;
                }
                const int64_t freshVer = versionOf((*fetched)[0]);
                if (freshVer <= 0) {
                    lib_.clearAttachmentTrash(t.key);
                    done = true;
                    break;
                }
                t.version = freshVer;
                lib_.updateAttachmentTrashVersion(t.key, freshVer);
                continue;
            }
            if (!res->failed.empty()) {
                log(LogLevel::Warn, "sync: trashing attachment %s refused: %s", t.key.c_str(),
                    res->failed.begin()->second.c_str());
                lib_.clearAttachmentTrash(t.key);
                done = true;
                break;
            }
            if (res->libraryVersion > 0) lib_.setObjectVersion(t.key, res->libraryVersion);
            lib_.clearAttachmentTrash(t.key);
            done = true;
        }
    }
    return true;
}

bool SyncEngine::pushScribbles(SyncReport& rep) {
    if (!fileStore_ || filesDir_.empty()) return true;
    namespace fs = std::filesystem;
    for (const ScribbleRecord& rec : lib_.dirtyScribbles(libId_)) {
        auto doc = parseScribbleDoc(rec.json);
        if (!doc) {
            log(LogLevel::Warn, "sync: scribble %s has invalid JSON; skipping", rec.attachmentKey.c_str());
            continue;
        }
        const std::string pdfBytes = encodeScribblePdf(*doc);
        if (pdfBytes.empty()) continue;

        std::error_code ec;
        const fs::path dir = fs::path(filesDir_) / rec.attachmentKey;
        fs::create_directories(dir, ec);
        const fs::path pdfPath = dir / "Scribbles.pdf";
        const fs::path tmpPath = dir / ".Scribbles.pdf.tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            out.write(pdfBytes.data(), static_cast<std::streamsize>(pdfBytes.size()));
            if (!out) {
                fs::remove(tmpPath, ec);
                rep.error = UserError{ErrorKind::DiskFull, "Couldn't write Scribbles.pdf to storage.", tmpPath.string()};
                return false;
            }
        }
        fs::rename(tmpPath, pdfPath, ec);
        if (ec) {
            fs::remove(tmpPath, ec);
            rep.error = UserError{ErrorKind::Other, "Couldn't save Scribbles.pdf.", ec.message()};
            return false;
        }

        const std::string md5 = md5OfFile(pdfPath.string());
        const int64_t mtimeMs = rec.updatedMs > 0 ? rec.updatedMs : nowMs();

        // 1. Ensure the attachment item exists on Zotero (child attachment for regular papers,
        // or top-level attachment linked via dc:relation for standalone PDFs).
        const bool standalone = lib_.isStandaloneAttachment(rec.itemKey);
        std::string scribbleTitle = kScribblesTitle;
        if (standalone) {
            std::string pdfTitle;
            if (auto it = lib_.zoteroItem(rec.itemKey); it && !it->title.empty()) pdfTitle = it->title;
            else if (auto a = lib_.attachment(rec.itemKey); a && !a->title.empty()) pdfTitle = a->title;
            else if (auto a = lib_.attachment(rec.itemKey); a && !a->filename.empty()) pdfTitle = a->filename;
            if (!pdfTitle.empty()) scribbleTitle = std::string(kScribblesTitle) + " \xe2\x80\x94 " + pdfTitle;
        }
        auto existing = lib_.attachment(rec.attachmentKey);
        int64_t attVersion = lib_.objectVersion(rec.attachmentKey);
        std::string oldMd5 = existing ? existing->md5 : std::string{};
        if (rec.createdHere || attVersion <= 0) {
            json obj;
            if (standalone) {
                const std::string relationUri =
                    libId_ != kMyLibrary
                        ? "http://zotero.org/groups/" + std::to_string(libId_) + "/items/" + rec.itemKey
                        : "http://zotero.org/users/" + std::to_string(api_.userId()) + "/items/" + rec.itemKey;
                obj = {{"key", rec.attachmentKey},
                       {"version", 0},
                       {"itemType", "attachment"},
                       {"linkMode", "imported_file"},
                       {"title", scribbleTitle},
                       {"filename", kScribblesFilename},
                       {"contentType", "application/pdf"},
                       {"tags", json::array({{{"tag", kScribblesTag}}})},
                       {"relations", {{"dc:relation", relationUri}}}};
            } else {
                obj = {{"key", rec.attachmentKey},
                       {"version", 0},
                       {"itemType", "attachment"},
                       {"parentItem", rec.itemKey},
                       {"linkMode", "imported_file"},
                       {"title", scribbleTitle},
                       {"filename", kScribblesFilename},
                       {"contentType", "application/pdf"},
                       {"tags", json::array()}};
            }
            json batch = json::array();
            batch.push_back(std::move(obj));

            bool created = false;
            for (int attempt = 0; attempt < 2 && !created; ++attempt) {
                UserError err;
                auto res = api_.createItems(batch, lib_.libraryVersion(libId_), &err);
                if (!res) {
                    rep.error = err;
                    return false;
                }
                if (res->preconditionFailed) {
                    if (attempt > 0) {
                        rep.error = UserError{ErrorKind::Other, "Zotero kept changing while saving Scribbles.pdf.",
                                              "HTTP 412 twice"};
                        return false;
                    }
                    SyncReport pulled = pull(nullptr);
                    rep.conflicts += pulled.conflicts;
                    rep.pluginEvents.insert(rep.pluginEvents.end(), pulled.pluginEvents.begin(),
                                            pulled.pluginEvents.end());
                    if (pulled.error) {
                        rep.error = pulled.error;
                        return false;
                    }
                    if (const int64_t v = lib_.objectVersion(rec.attachmentKey); v > 0) {
                        attVersion = v;
                        if (auto a = lib_.attachment(rec.attachmentKey)) oldMd5 = a->md5;
                        created = true;
                        break;
                    }
                    continue;
                }
                if (!res->successKeys.empty() || !res->unchangedKeys.empty()) {
                    attVersion = res->libraryVersion > 0 ? res->libraryVersion : 1;
                    if (res->libraryVersion > 0) lib_.setLibraryVersion(libId_, res->libraryVersion);
                    lib_.recordScribbleAttachment(rec.itemKey, rec.attachmentKey, libId_, attVersion, standalone,
                                                  scribbleTitle);
                    created = true;
                } else if (!res->failed.empty()) {
                    // Check if the attachment already exists on Zotero (e.g. earlier answer lost).
                    UserError err2;
                    auto fetched = api_.fetch("items", {rec.attachmentKey}, &err2);
                    if (fetched && !fetched->empty()) {
                        auto tx = lib_.begin();
                        for (const auto& o : *fetched) apply(o, rep);
                        tx.commit();
                        if (const int64_t v = lib_.objectVersion(rec.attachmentKey); v > 0) {
                            attVersion = v;
                            if (auto a = lib_.attachment(rec.attachmentKey)) oldMd5 = a->md5;
                            created = true;
                        }
                    }
                    if (!created) {
                        rep.error = UserError{ErrorKind::Other, "Zotero refused creating Scribbles.pdf.",
                                              res->failed.begin()->second};
                        return false;
                    }
                }
            }
        }

        // 2. Upload the Scribbles.pdf file bytes (WebDAV or Zotero Storage).
        AttachmentRecord att;
        att.key = rec.attachmentKey;
        att.parentKey = standalone ? std::string{} : rec.itemKey;
        att.relationKey = standalone ? rec.itemKey : std::string{};
        att.lib = libId_;
        att.title = scribbleTitle;
        att.filename = kScribblesFilename;
        att.contentType = "application/pdf";
        att.linkMode = "imported_file";
        att.md5 = md5;
        att.mtime = mtimeMs;
        att.state = AttachmentRecord::State::Local;
        att.localPath = pdfPath.string();

        bool remoteGone = false;
        for (int attempt = 0; attempt < 2; ++attempt) {
            UserError err;
            const UploadOutcome up = fileStore_->uploadFile(att, pdfPath.string(), oldMd5, &err);
            if (up.ok) {
                if (up.newVersion > 0) attVersion = up.newVersion;
                if (up.needsApiMetadataPatch) {
                    // WebDAV writes <key>.zip + <key>.prop on the WebDAV server without touching
                    // api.zotero.org. PATCH md5 + mtime so Zotero Desktop knows a newer file is
                    // waiting on WebDAV and subsequent pulls match our local md5.
                    for (int pAttempt = 0; pAttempt < 2; ++pAttempt) {
                        if (attVersion <= 0) {
                            UserError ferr;
                            auto fetched = api_.fetch("items", {rec.attachmentKey}, &ferr);
                            if (!fetched) {
                                rep.error = ferr;
                                return false;
                            }
                            if (fetched->empty()) {
                                remoteGone = true;
                                lib_.onRemoteAttachmentRemoved(rec.attachmentKey);
                                break;
                            }
                            if (const int64_t v = (*fetched)[0].value("version", int64_t{0}); v > 0) {
                                attVersion = v;
                                lib_.setObjectVersion(rec.attachmentKey, v);
                            }
                        }
                        UserError perr;
                        auto pres = api_.patchItem(rec.attachmentKey, json{{"md5", md5}, {"mtime", mtimeMs}},
                                                   attVersion, &perr);
                        if (!pres) {
                            rep.error = perr;
                            return false;
                        }
                        if (pres->gone) {
                            remoteGone = true;
                            lib_.onRemoteAttachmentRemoved(rec.attachmentKey);
                            break;
                        }
                        if (pres->preconditionFailed) {
                            if (pAttempt > 0) {
                                rep.error = UserError{ErrorKind::Other,
                                                      "Zotero kept changing while updating Scribbles.pdf.",
                                                      "HTTP 412 twice"};
                                return false;
                            }
                            UserError ferr;
                            auto fetched = api_.fetch("items", {rec.attachmentKey}, &ferr);
                            if (!fetched) {
                                rep.error = ferr;
                                return false;
                            }
                            if (fetched->empty()) {
                                remoteGone = true;
                                lib_.onRemoteAttachmentRemoved(rec.attachmentKey);
                                break;
                            }
                            if (const int64_t v = (*fetched)[0].value("version", int64_t{0}); v > 0) {
                                attVersion = v;
                                lib_.setObjectVersion(rec.attachmentKey, v);
                            }
                            continue;
                        }
                        if (!pres->failed.empty()) {
                            rep.error = UserError{ErrorKind::Other,
                                                  "Zotero refused updating Scribbles.pdf metadata.",
                                                  pres->failed.begin()->second};
                            return false;
                        }
                        if (pres->libraryVersion > 0) attVersion = pres->libraryVersion;
                        break;
                    }
                }
                break;
            }
            if (up.preconditionFailed) {
                // Zotero Storage returned 412 because our cached oldMd5 drifted from Zotero's
                // current file hash. Refresh remote md5 + version and retry once.
                if (attempt > 0) {
                    rep.error = UserError{ErrorKind::Other, "Zotero kept changing while uploading Scribbles.pdf.",
                                          "HTTP 412 twice"};
                    return false;
                }
                UserError ferr;
                auto fetched = api_.fetch("items", {rec.attachmentKey}, &ferr);
                if (!fetched) {
                    rep.error = ferr;
                    return false;
                }
                if (fetched->empty()) {
                    oldMd5.clear();
                } else {
                    const auto& o = (*fetched)[0];
                    oldMd5 = o.contains("data") && o["data"].is_object() ? o["data"].value("md5", std::string{})
                                                                         : std::string{};
                    if (const int64_t v = o.value("version", int64_t{0}); v > 0) {
                        attVersion = v;
                        lib_.setObjectVersion(rec.attachmentKey, v);
                    }
                }
                continue;
            }
            rep.error = err;
            return false;
        }
        if (remoteGone) continue;
        lib_.markScribbleSynced(rec.itemKey, rec.attachmentKey, md5, mtimeMs, attVersion, pdfPath.string(),
                                standalone, scribbleTitle, rec.updatedMs);
        ++rep.itemsUpdated;
    }
    return true;
}

}  // namespace zk
