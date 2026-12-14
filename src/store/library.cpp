#include "store/library.h"

#include "core/log.h"

#include <cctype>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <glib.h>

#include <chrono>
#include <ctime>
#include <random>

namespace zk {

using nlohmann::json;

namespace {

constexpr int64_t kSchemaVersion = 15;

// The files the Kindle reads (isReadableType), kept in Zotero (not linked), as SQL over attachments
// (`a` the table's alias with its dot, or ""). Excludes our companion Scribbles.pdf notebook so
// opening a paper never confuses it with its scribble attachment.
std::string readableFile(const std::string& a = "") {
    return a + "contentType IN ('application/epub+zip', 'application/pdf', 'text/html') AND " + a +
           "linkMode NOT IN ('linked_file', 'linked_url') AND " + a + "filename != 'Scribbles.pdf'";
}
// Sets items' readableKey/readableType (reindex(), and once over the whole library for snapshots).
const char* const kReadableUpdate =
    "UPDATE items SET (readableKey, readableType) = (SELECT coalesce(a.key, ''), coalesce(CASE a.contentType "
    "  WHEN 'application/epub+zip' THEN 'EPUB' WHEN 'application/pdf' THEN 'PDF' WHEN 'text/html' THEN 'WEB' END, '') "
    "  FROM (SELECT 1) LEFT JOIN (SELECT key, contentType FROM attachments "
    "    WHERE (parentKey = items.key OR (key = items.key AND parentKey = '')) "
    "      AND contentType IN ('application/epub+zip', 'application/pdf', 'text/html') "
    "      AND linkMode NOT IN ('linked_file', 'linked_url') "
    "      AND filename != 'Scribbles.pdf' "
    "    ORDER BY CASE contentType WHEN 'application/epub+zip' THEN 0 WHEN 'application/pdf' THEN 1 ELSE 2 END, key "
    "    LIMIT 1) a) ";

// An item's files in the order rows pick them: EPUB, then PDF, then a web snapshot.
int readableRank(const std::string& contentType) {
    return contentType == "application/epub+zip" ? 0 : contentType == "application/pdf" ? 1 : isWebSnapshot(contentType) ? 2 : 3;
}

// Deletes an attachment's downloaded copy: the file, and its <files>/<attachmentKey>/ folder.
void deleteDownloadedCopy(const std::string& attachmentKey, const std::string& localPath) {
    if (attachmentKey.empty() || localPath.empty()) return;
    const std::filesystem::path file(localPath);
    std::error_code ec;
    std::filesystem::remove(file, ec);
    if (file.parent_path().filename() == attachmentKey) std::filesystem::remove_all(file.parent_path(), ec);
}

// The current schema (PRAGMA user_version = kSchemaVersion). Text-heavy columns default to '' so reads never see NULL.
// items.id is the stable rowid the FTS index points at (a VACUUM can't renumber it).
// readableKey/readableType: the item's file to open (EPUB, else PDF, else a web snapshot: 'EPUB', 'PDF',
// 'WEB'), kept by reindex().
// titleKey/authorKey: listSortKey() of the title and of sortCreator, kept by upsertItem().
const char* kSchema = R"sql(
CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE items (
  id INTEGER PRIMARY KEY, key TEXT NOT NULL UNIQUE, version INTEGER NOT NULL DEFAULT 0, itemType TEXT NOT NULL DEFAULT '',
  title TEXT NOT NULL DEFAULT '', date TEXT NOT NULL DEFAULT '', publication TEXT NOT NULL DEFAULT '',
  parentKey TEXT NOT NULL DEFAULT '', creators TEXT NOT NULL DEFAULT '[]', collections TEXT NOT NULL DEFAULT '[]',
  tags TEXT NOT NULL DEFAULT '[]', dateAdded TEXT NOT NULL DEFAULT '', dateModified TEXT NOT NULL DEFAULT '',
  json TEXT NOT NULL DEFAULT '{}', creatorsText TEXT NOT NULL DEFAULT '', tagsText TEXT NOT NULL DEFAULT '',
  year TEXT NOT NULL DEFAULT '', sortCreator TEXT NOT NULL DEFAULT '', readableKey TEXT NOT NULL DEFAULT '',
  readableType TEXT NOT NULL DEFAULT '', titleKey TEXT NOT NULL DEFAULT '', authorKey TEXT NOT NULL DEFAULT '',
  lib INTEGER NOT NULL DEFAULT 0);
CREATE INDEX items_recent ON items(parentKey, dateAdded DESC);
CREATE INDEX items_title ON items(parentKey, title COLLATE NOCASE);
CREATE INDEX items_author ON items(parentKey, sortCreator COLLATE NOCASE, title COLLATE NOCASE);
CREATE INDEX items_year ON items(parentKey, year DESC, titleKey);
CREATE INDEX items_readable ON items(parentKey, readableType);
CREATE INDEX items_titlekey ON items(parentKey, titleKey);
CREATE INDEX items_authorkey ON items(parentKey, authorKey, titleKey);
CREATE TABLE reading_state (itemKey TEXT PRIMARY KEY, attachmentKey TEXT NOT NULL DEFAULT '',
  openedMs INTEGER NOT NULL DEFAULT 0, progress REAL NOT NULL DEFAULT 0, location TEXT NOT NULL DEFAULT '');
CREATE INDEX reading_state_opened ON reading_state(openedMs DESC);
CREATE TABLE file_reading (attachmentKey TEXT PRIMARY KEY, location TEXT NOT NULL DEFAULT '', progress REAL NOT NULL DEFAULT 0);
CREATE TABLE item_collections (itemKey TEXT NOT NULL, collectionKey TEXT NOT NULL, PRIMARY KEY (collectionKey, itemKey));
CREATE INDEX item_collections_item ON item_collections(itemKey);
CREATE TABLE collections (key TEXT PRIMARY KEY, name TEXT NOT NULL DEFAULT '', parentKey TEXT NOT NULL DEFAULT '', version INTEGER NOT NULL DEFAULT 0,
  lib INTEGER NOT NULL DEFAULT 0);
CREATE INDEX collections_parent ON collections(parentKey);
CREATE TABLE attachments (
  key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', contentType TEXT NOT NULL DEFAULT '',
  filename TEXT NOT NULL DEFAULT '', md5 TEXT NOT NULL DEFAULT '', linkMode TEXT NOT NULL DEFAULT '',
  mtime INTEGER NOT NULL DEFAULT 0, localPath TEXT NOT NULL DEFAULT '', state INTEGER NOT NULL DEFAULT 0,
  title TEXT NOT NULL DEFAULT '', lib INTEGER NOT NULL DEFAULT 0, relationKey TEXT NOT NULL DEFAULT '');
CREATE INDEX attachments_parent ON attachments(parentKey);
CREATE INDEX attachments_relation ON attachments(relationKey) WHERE relationKey != '';
CREATE TABLE annotations (
  key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', type TEXT NOT NULL DEFAULT '', text TEXT NOT NULL DEFAULT '',
  comment TEXT NOT NULL DEFAULT '', color TEXT NOT NULL DEFAULT '', pageLabel TEXT NOT NULL DEFAULT '',
  sortIndex TEXT NOT NULL DEFAULT '', position TEXT NOT NULL DEFAULT '', tags TEXT NOT NULL DEFAULT '[]',
  version INTEGER NOT NULL DEFAULT 0, dirty INTEGER NOT NULL DEFAULT 0, conflict INTEGER NOT NULL DEFAULT 0,
  createdHere INTEGER NOT NULL DEFAULT 0, json TEXT NOT NULL DEFAULT '{}', dateModified TEXT NOT NULL DEFAULT '',
  deletedHere INTEGER NOT NULL DEFAULT 0, localOnly INTEGER NOT NULL DEFAULT 0, conflictOf TEXT NOT NULL DEFAULT '',
  lib INTEGER NOT NULL DEFAULT 0, authorId INTEGER NOT NULL DEFAULT 0, authorName TEXT NOT NULL DEFAULT '');
CREATE INDEX annotations_modified ON annotations(dateModified DESC);
CREATE INDEX annotations_parent ON annotations(parentKey, sortIndex);
CREATE INDEX annotations_dirty ON annotations(dirty) WHERE dirty = 1;
CREATE TABLE notes (
  key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', html TEXT NOT NULL DEFAULT '', version INTEGER NOT NULL DEFAULT 0,
  json TEXT NOT NULL DEFAULT '{}', dateModified TEXT NOT NULL DEFAULT '', createdBy TEXT NOT NULL DEFAULT '',
  lib INTEGER NOT NULL DEFAULT 0);
CREATE INDEX notes_parent ON notes(parentKey);
CREATE TABLE tracked_attachments (key TEXT PRIMARY KEY);
CREATE TABLE object_versions (key TEXT PRIMARY KEY, version INTEGER NOT NULL);
CREATE TABLE reading_positions (attachmentKey TEXT PRIMARY KEY, remote TEXT NOT NULL DEFAULT '',
  remoteVersion INTEGER NOT NULL DEFAULT 0, local TEXT NOT NULL DEFAULT '', dirty INTEGER NOT NULL DEFAULT 0,
  remoteNew INTEGER NOT NULL DEFAULT 0, lastSent TEXT NOT NULL DEFAULT '');
CREATE TABLE read_marks (itemKey TEXT PRIMARY KEY, read INTEGER NOT NULL, tag TEXT NOT NULL);
CREATE VIRTUAL TABLE item_fts USING fts5(title, creators, publication, tags,
  tokenize='unicode61 remove_diacritics 2');
)sql";

// Group libraries (schema 12): one row per Zotero group the key reaches, My Library being 0 in
// every object table's `lib` and keeping its sync state in meta. Per group: its sync versions and
// one-off catch-ups (as My Library's meta keys), what discovery read (groupVersion: GET /groups/<id>'s
// version; libraryEditing, fileEditing: "members" | "admins" | "none"; admin: the user is its owner
// or an admin; keyRead, keyWrite: the API key's access), canEdit / canEditFiles worked out from
// those, and the user's switch (enabled) and gone (no longer listed for the key).
const char* kLibraries = R"sql(
CREATE TABLE IF NOT EXISTS libraries (id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT '',
  groupVersion INTEGER NOT NULL DEFAULT 0, libraryVersion INTEGER NOT NULL DEFAULT 0,
  settingsVersion INTEGER NOT NULL DEFAULT 0, annotationsVersion INTEGER NOT NULL DEFAULT 0,
  notesBackfill INTEGER NOT NULL DEFAULT 0, attachmentTitlesBackfill INTEGER NOT NULL DEFAULT 0,
  owner INTEGER NOT NULL DEFAULT 0, admin INTEGER NOT NULL DEFAULT 0,
  libraryEditing TEXT NOT NULL DEFAULT '', fileEditing TEXT NOT NULL DEFAULT '',
  keyRead INTEGER NOT NULL DEFAULT 1, keyWrite INTEGER NOT NULL DEFAULT 0,
  canEdit INTEGER NOT NULL DEFAULT 0, canEditFiles INTEGER NOT NULL DEFAULT 0,
  enabled INTEGER NOT NULL DEFAULT 1, gone INTEGER NOT NULL DEFAULT 0);
)sql";

// Per-paper vector scratchpad notebooks (schema 13), synced as a single child "Scribbles.pdf" attachment.
const char* kScribbleDocs = R"sql(
CREATE TABLE IF NOT EXISTS scribble_docs (
  itemKey TEXT PRIMARY KEY,
  attachmentKey TEXT NOT NULL DEFAULT '',
  lib INTEGER NOT NULL DEFAULT 0,
  json TEXT NOT NULL DEFAULT '{}',
  dirty INTEGER NOT NULL DEFAULT 0,
  createdHere INTEGER NOT NULL DEFAULT 0,
  updatedMs INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS scribble_docs_att ON scribble_docs(attachmentKey);
)sql";

// User-initiated attachment deletions queued as PATCH /items/<key> {"deleted": 1} (schema 14).
const char* kAttachmentTrashes = R"sql(
CREATE TABLE IF NOT EXISTS attachment_trashes (
  key TEXT PRIMARY KEY,
  lib INTEGER NOT NULL DEFAULT 0,
  version INTEGER NOT NULL DEFAULT 0
);
)sql";

// Full library tag directory fetched from Zotero GET /tags (schema 15), covering annotation-only
// tags even when annotations aren't pulled locally.
const char* kLibraryTags = R"sql(
CREATE TABLE IF NOT EXISTS library_tags (
  lib INTEGER NOT NULL DEFAULT 0,
  tag TEXT NOT NULL,
  numItems INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (lib, tag)
);
)sql";

// Shown: My Library's, or an enabled group's still there (`alias` with its dot, or "").
std::string shownLib(const std::string& a) {
    return " AND (" + a + "lib = 0 OR " + a + "lib IN (SELECT id FROM libraries WHERE enabled = 1 AND gone = 0 AND keyRead = 1))";
}

// Highlight and note search (the Notes tab): kept by triggers, so every write to annotations counts.
const char* kNoteSearch = R"sql(
CREATE VIRTUAL TABLE IF NOT EXISTS note_fts USING fts5(text, comment, tags, tokenize='unicode61 remove_diacritics 2');
CREATE TRIGGER IF NOT EXISTS annotations_fts_insert AFTER INSERT ON annotations BEGIN
  INSERT INTO note_fts(rowid, text, comment, tags) VALUES (new.rowid, new.text, new.comment, new.tags);
END;
CREATE TRIGGER IF NOT EXISTS annotations_fts_delete AFTER DELETE ON annotations BEGIN
  DELETE FROM note_fts WHERE rowid = old.rowid;
END;
CREATE TRIGGER IF NOT EXISTS annotations_fts_update AFTER UPDATE ON annotations BEGIN
  DELETE FROM note_fts WHERE rowid = old.rowid;
  INSERT INTO note_fts(rowid, text, comment, tags) VALUES (new.rowid, new.text, new.comment, new.tags);
END;
)sql";

// Changes plugins asked for (Library::queuePluginChange). kind and state as plugin_changes.h names
// them; seq is the order they were asked in.
const char* kPluginChanges = R"sql(
CREATE TABLE IF NOT EXISTS plugin_changes (id TEXT PRIMARY KEY, seq INTEGER NOT NULL, pluginId TEXT NOT NULL,
  kind TEXT NOT NULL, itemKey TEXT NOT NULL DEFAULT '', parentKey TEXT NOT NULL DEFAULT '', value TEXT NOT NULL DEFAULT '',
  dependsOn TEXT NOT NULL DEFAULT '', state TEXT NOT NULL DEFAULT 'pending', message TEXT NOT NULL DEFAULT '',
  createdMs INTEGER NOT NULL DEFAULT 0, sentMs INTEGER NOT NULL DEFAULT 0);
CREATE INDEX IF NOT EXISTS plugin_changes_item ON plugin_changes(itemKey, state);
CREATE INDEX IF NOT EXISTS plugin_changes_plugin ON plugin_changes(pluginId, seq);
CREATE INDEX IF NOT EXISTS plugin_changes_state ON plugin_changes(state, seq);
CREATE INDEX IF NOT EXISTS plugin_changes_depends ON plugin_changes(dependsOn) WHERE dependsOn != '';
)sql";

// Not in the trash by a plugin change still to be sent (the item is `alias`.key): such an item
// is hidden from lists, search and details until the change is sent or withdrawn.
std::string notTrashed(const std::string& keyColumn) {
    return " AND NOT EXISTS (SELECT 1 FROM plugin_changes p WHERE p.itemKey = " + keyColumn +
           " AND p.kind = 'trash' AND p.state = 'pending')";
}

// Version 6 on an older database: book search without highlight text (then kNoteSearch, filled).
const char* kVersion6 = R"sql(
DROP TABLE IF EXISTS item_fts;
CREATE VIRTUAL TABLE item_fts USING fts5(title, creators, publication, tags,
  tokenize='unicode61 remove_diacritics 2');
)sql";

const char* kItemColumns =
    "items.key, items.version, items.itemType, items.title, items.date, items.publication, items.parentKey, "
    "items.creators, items.collections, items.tags, items.dateAdded, items.dateModified, items.json, items.year, items.lib";

std::vector<std::string> strings(const std::string& text) {
    auto j = json::parse(text, nullptr, false);
    std::vector<std::string> out;
    if (j.is_array())
        for (const auto& v : j)
            if (v.is_string()) out.push_back(v.get<std::string>());
    return out;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
    return s;
}

ItemRecord readItem(const Stmt& st) {
    ItemRecord r;
    r.key = st.text(0);
    r.version = st.integer(1);
    r.itemType = st.text(2);
    r.title = st.text(3);
    r.date = st.text(4);
    r.publication = st.text(5);
    r.parentKey = st.text(6);
    auto creators = json::parse(st.text(7), nullptr, false);
    if (creators.is_array())
        for (const auto& c : creators)
            r.creators.push_back({c.value("first", ""), c.value("last", ""), c.value("name", ""), c.value("type", "")});
    r.collections = strings(st.text(8));
    r.tags = strings(st.text(9));
    r.dateAdded = st.text(10);
    r.dateModified = st.text(11);
    r.json = st.text(12);
    r.year = st.text(13);
    r.lib = st.integer(14);
    return r;
}

std::vector<ItemRecord> readItems(Stmt& st) {
    std::vector<ItemRecord> out;
    while (st.step()) out.push_back(readItem(st));
    return out;
}

const char* kAnnotationColumns =
    "key, parentKey, type, text, comment, color, pageLabel, sortIndex, position, tags, version, dirty, conflict, "
    "createdHere, json, dateModified, deletedHere, localOnly, conflictOf, lib, authorId, authorName";

// Reads the kAnnotationColumns of the current row, starting at column `at`.
AnnotationRecord readAnnotation(Stmt& st, int at = 0) {
    AnnotationRecord a;
    a.key = st.text(at + 0);
    a.parentKey = st.text(at + 1);
    a.type = st.text(at + 2);
    a.text = st.text(at + 3);
    a.comment = st.text(at + 4);
    a.color = st.text(at + 5);
    a.pageLabel = st.text(at + 6);
    a.sortIndex = st.text(at + 7);
    a.position = st.text(at + 8);
    a.tags = strings(st.text(at + 9));
    a.version = st.integer(at + 10);
    a.dirty = st.integer(at + 11) != 0;
    a.conflict = st.integer(at + 12) != 0;
    a.createdHere = st.integer(at + 13) != 0;
    a.json = st.text(at + 14);
    a.dateModified = st.text(at + 15);
    a.deletedHere = st.integer(at + 16) != 0;
    a.localOnly = st.integer(at + 17) != 0;
    a.conflictOf = st.text(at + 18);
    a.lib = st.integer(at + 19);
    a.authorId = st.integer(at + 20);
    a.authorName = st.text(at + 21);
    return a;
}

std::vector<AnnotationRecord> readAnnotations(Stmt& st) {
    std::vector<AnnotationRecord> out;
    while (st.step()) out.push_back(readAnnotation(st));
    return out;
}

// "2026-11-07T09:30:00Z", as Zotero writes dateModified.
std::string nowUtc() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

const char* kAttachmentColumns =
    "key, parentKey, contentType, filename, md5, linkMode, mtime, localPath, state, title, lib, relationKey";

std::vector<AttachmentRecord> readAttachments(Stmt& st) {
    std::vector<AttachmentRecord> out;
    while (st.step()) {
        AttachmentRecord a;
        a.key = st.text(0);
        a.parentKey = st.text(1);
        a.contentType = st.text(2);
        a.filename = st.text(3);
        a.md5 = st.text(4);
        a.linkMode = st.text(5);
        a.mtime = st.integer(6);
        a.localPath = st.text(7);
        a.state = static_cast<AttachmentRecord::State>(st.integer(8));
        a.title = st.text(9);
        a.lib = st.integer(10);
        a.relationKey = st.text(11);
        out.push_back(std::move(a));
    }
    return out;
}

// User text -> an FTS5 query where every word is a quoted prefix term: `neur net` -> `"neur"* "net"*`.
// ASCII punctuation separates words, so nothing the user types can break the query syntax.
std::string ftsQuery(const std::string& input) {
    std::string out, word;
    auto flush = [&] {
        if (!word.empty()) out += (out.empty() ? "\"" : " \"") + word + "\"*";
        word.clear();
    };
    for (unsigned char c : input) {
        if (c < 0x80 && !std::isalnum(c)) flush();
        else word += static_cast<char>(c);
    }
    flush();
    return out;
}

// lib: the library of what it made or changes (its item, or its note), as the store has it now.
const char* kChangeColumns =
    "id, pluginId, kind, itemKey, value, parentKey, dependsOn, state, message, createdMs, sentMs, "
    "coalesce((SELECT lib FROM items WHERE key = plugin_changes.itemKey), (SELECT lib FROM notes WHERE key = "
    "plugin_changes.itemKey), (SELECT lib FROM items WHERE key = plugin_changes.parentKey), 0)";

PluginChange readChange(const Stmt& st) {
    PluginChange c;
    c.id = st.text(0);
    c.pluginId = st.text(1);
    kindFromName(st.text(2), c.kind);
    c.itemKey = st.text(3);
    c.value = st.text(4);
    c.parentKey = st.text(5);
    c.dependsOn = st.text(6);
    stateFromName(st.text(7), c.state);
    c.message = st.text(8);
    c.createdMs = st.integer(9);
    c.sentMs = st.integer(10);
    c.lib = st.integer(11);
    return c;
}

// Zotero's data JSON with its "tags" and "collections" filled from these if it has none (a record
// made without Zotero's data): then the JSON always holds the base the pending changes apply to.
std::string withBaseLists(const std::string& data, const std::vector<std::string>& tags,
                          const std::vector<std::string>& collections) {
    json d = json::parse(data, nullptr, false);
    if (!d.is_object()) d = json::object();
    if (d.contains("tags") && d["tags"].is_array() && d.contains("collections") && d["collections"].is_array())
        return data;
    if (!d.contains("tags") || !d["tags"].is_array()) {
        d["tags"] = json::array();
        for (const auto& t : tags) d["tags"].push_back({{"tag", t}});
    }
    if (!d.contains("collections") || !d["collections"].is_array()) d["collections"] = collections;
    return d.dump();
}

// The tags and collections in Zotero's data JSON; false if it has none.
bool baseLists(const std::string& data, std::vector<std::string>& tags, std::vector<std::string>& collections) {
    json d = json::parse(data, nullptr, false);
    if (!d.is_object() || !d.contains("tags") || !d["tags"].is_array() || !d.contains("collections") ||
        !d["collections"].is_array())
        return false;
    tags.clear();
    for (const auto& t : d["tags"])
        if (t.is_object() && t.contains("tag") && t["tag"].is_string()) tags.push_back(t["tag"].get<std::string>());
    collections.clear();
    for (const auto& c : d["collections"])
        if (c.is_string()) collections.push_back(c.get<std::string>());
    return true;
}

}  // namespace

Transaction::Transaction(Library& lib) : lib_(lib) {
    lib_.guarded([&] { lib_.db_.exec("BEGIN IMMEDIATE"); });
    lib_.inTx_ = true;
}

Transaction::~Transaction() {
    if (done_) return;
    lib_.inTx_ = false;
    lib_.pending_.clear();
    if (!sqlite3_get_autocommit(lib_.db_.raw())) {
        try {
            lib_.db_.exec("ROLLBACK");
        } catch (const DbError&) {
        }
    }
}

void Transaction::commit() {
    lib_.guarded([&] {
        lib_.inTx_ = false;
        for (const auto& key : lib_.pending_) lib_.reindex(key);
        lib_.pending_.clear();
        lib_.db_.exec("COMMIT");
    });
    done_ = true;
}

namespace {

bool isMark(gunichar c) {
    const GUnicodeType t = g_unichar_type(c);
    return t == G_UNICODE_NON_SPACING_MARK || t == G_UNICODE_SPACING_MARK || t == G_UNICODE_ENCLOSING_MARK;
}

// Case and accents folded away: "Über" -> "uber", "Ёлка" -> "елка".
std::string folded(const char* text) {
    gchar* nfd = g_utf8_normalize(text, -1, G_NORMALIZE_NFD);
    if (!nfd) return "";
    std::string bare;
    for (const gchar* p = nfd; *p; p = g_utf8_next_char(p)) {
        const gunichar c = g_utf8_get_char(p);
        if (isMark(c)) continue;
        char buf[6];
        bare.append(buf, static_cast<size_t>(g_unichar_to_utf8(c, buf)));
    }
    g_free(nfd);
    gchar* f = g_utf8_casefold(bare.c_str(), -1);
    std::string out = f ? f : "";
    g_free(f);
    return out;
}

// "1A", "2Ж" or "3#": the letter a title or name is filed under.
std::string initialOf(gunichar c) {
    if (g_unichar_isdigit(c)) return "3#";
    gunichar u = g_unichar_toupper(c);
    if (u == 0x0401) u = 0x0415;  // Ё with Е
    char buf[6];
    if (u >= 0x0410 && u <= 0x042F) return "2" + std::string(buf, static_cast<size_t>(g_unichar_to_utf8(u, buf)));
    switch (u) {  // letters without a decomposition
        case 0x00C6: return "1A";                          // Æ
        case 0x0152: case 0x00D8: return "1O";             // Œ Ø
        case 0x0141: return "1L";                          // Ł
        case 0x0110: case 0x00D0: return "1D";             // Đ Ð
        case 0x1E9E: case 0x00DF: return "1S";             // ẞ ß
        default: break;
    }
    // The base letter of an accented one (É -> E). g_utf8_normalize, not g_unichar_fully_decompose:
    // the Kindle's GLib predates 2.30.
    if (char* nfd = g_utf8_normalize(buf, g_unichar_to_utf8(u, buf), G_NORMALIZE_NFD)) {
        u = g_unichar_toupper(g_utf8_get_char(nfd));
        g_free(nfd);
    }
    if (u >= 'A' && u <= 'Z') return std::string("1") + static_cast<char>(u);
    return "3#";
}

}  // namespace

// Numbers in their order, not the characters': each run of digits becomes its digit count, then the
// digits ("Lecture 2" before "Lecture 10"). Leading zeros are kept after the count, so "02" follows "2".
static std::string numbersInOrder(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] < '0' || text[i] > '9') {
            out += text[i++];
            continue;
        }
        size_t j = i;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') ++j;
        size_t first = i;
        while (first + 1 < j && text[first] == '0') ++first;  // the value's digits
        const size_t n = std::min<size_t>(j - first, 99);
        out += static_cast<char>('0' + n / 10);
        out += static_cast<char>('0' + n % 10);
        out.append(text, first, j - first);
        out.append(text, i, first - i);  // leading zeros, last: a tie-break only
        i = j;
    }
    return out;
}

std::string listSortKey(const std::string& text) {
    if (!g_utf8_validate(text.c_str(), static_cast<gssize>(text.size()), nullptr)) return "3#\x1f";
    const char* p = text.c_str();
    while (*p && !g_unichar_isalnum(g_utf8_get_char(p))) p = g_utf8_next_char(p);  // quotes, brackets, spaces
    if (!*p) return "3#\x1f" + numbersInOrder(folded(text.c_str()));
    return initialOf(g_utf8_get_char(p)) + "\x1f" + numbersInOrder(folded(p));
}

// Zotero's (ICU's) order of the ASCII punctuation and symbols, all before digits and letters.
static constexpr std::string_view kPunctuationOrder = "_-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$";

// Punctuation and spaces as bytes below the digits, in that order: a space \x02, ASCII punctuation
// \x03 + its rank, any other \x04 + itself (then by code point).
static std::string punctuationFirst(const std::string& text) {
    std::string out;
    for (const char* p = text.c_str(); *p; p = g_utf8_next_char(p)) {
        const gunichar c = g_utf8_get_char(p);
        const char* next = g_utf8_next_char(p);
        if (g_unichar_isalnum(c) || isMark(c)) {
            out.append(p, static_cast<size_t>(next - p));
        } else if (g_unichar_isspace(c)) {
            out += '\x02';
        } else if (const size_t rank = c < 0x80 ? kPunctuationOrder.find(static_cast<char>(c)) : std::string_view::npos;
                   rank != std::string_view::npos) {
            out += '\x03';
            out += static_cast<char>(0x20 + rank);
        } else {
            out += '\x04';
            out.append(p, static_cast<size_t>(next - p));
        }
    }
    return out;
}

std::string collectionSortKey(const std::string& name) {
    if (!g_utf8_validate(name.c_str(), static_cast<gssize>(name.size()), nullptr)) return "3#\x1f";
    const gunichar first = g_utf8_get_char(name.c_str());
    const bool letter = first && g_unichar_isalpha(first);
    return (letter ? initialOf(first) : std::string("0#")) + "\x1f" + punctuationFirst(numbersInOrder(folded(name.c_str())));
}

Library::Library(Db& db) : db_(db) {
    guarded([&] {
        migrate();
        readSnapshots();
    });
}

// 0.7: web snapshots became readable. Once per library, items pick their file again (a lone
// snapshot is now one), and Zotero's snapshot annotations go: the Kindle doesn't show them (Zotero
// places them with CSS selectors), and the sync no longer keeps them.
void Library::readSnapshots() {
    if (meta("webSnapshots") == "1") return;
    for (const char* table : {"items", "attachments", "annotations"}) {  // a test's partial schema
        Stmt st = db_.prepare("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
        st.bind(1, std::string(table));
        if (!st.step()) return;
    }
    db_.exec("BEGIN");
    try {
        db_.exec(kReadableUpdate);
        db_.exec("DELETE FROM annotations WHERE parentKey IN (SELECT key FROM attachments WHERE contentType = 'text/html')");
        setMeta("webSnapshots", "1");
        db_.exec("COMMIT");
    } catch (...) {
        try {
            db_.exec("ROLLBACK");
        } catch (const DbError&) {
        }
        throw;
    }
}

template <class F> auto Library::guarded(F&& f) -> decltype(f()) {
    try {
        return f();
    } catch (const DbError& e) {
        if (e.diskFull())
            lastError_ = {ErrorKind::DiskFull, "Storage is full. Free some space on the Kindle, then sync again.", e.what()};
        else
            lastError_ = {ErrorKind::Other, "The library database failed (" + db_.path() + ").", e.what()};
        throw;
    }
}

void Library::migrate() {
    const int64_t version = db_.userVersion();
    if (version >= kSchemaVersion) return;
    db_.exec("BEGIN");
    try {
        if (version >= 2 && version < kSchemaVersion) {
            // Versions 2+ may hold unsent Kindle work, so they are extended in place, never rebuilt.
            if (version == 2)
                db_.exec(
                    "ALTER TABLE annotations ADD COLUMN deletedHere INTEGER NOT NULL DEFAULT 0;"
                    "ALTER TABLE annotations ADD COLUMN localOnly INTEGER NOT NULL DEFAULT 0;"
                    "ALTER TABLE annotations ADD COLUMN conflictOf TEXT NOT NULL DEFAULT '';");
            db_.exec(  // version 4: reading positions
                "CREATE TABLE IF NOT EXISTS reading_positions (attachmentKey TEXT PRIMARY KEY, remote TEXT NOT NULL "
                "DEFAULT '', remoteVersion INTEGER NOT NULL DEFAULT 0, local TEXT NOT NULL DEFAULT '', dirty INTEGER "
                "NOT NULL DEFAULT 0, remoteNew INTEGER NOT NULL DEFAULT 0, lastSent TEXT NOT NULL DEFAULT '');");
            db_.exec(  // version 5: read marks
                "CREATE TABLE IF NOT EXISTS read_marks (itemKey TEXT PRIMARY KEY, read INTEGER NOT NULL, tag TEXT NOT NULL);");
            if (version < 6) db_.exec(kVersion6);  // a version 6 database has this index already
            db_.exec(  // version 7: Zotero notes
                "CREATE TABLE IF NOT EXISTS notes (key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', html TEXT NOT "
                "NULL DEFAULT '', version INTEGER NOT NULL DEFAULT 0, json TEXT NOT NULL DEFAULT '{}', dateModified TEXT NOT "
                "NULL DEFAULT '', createdBy TEXT NOT NULL DEFAULT '');"
                "CREATE INDEX IF NOT EXISTS notes_parent ON notes(parentKey);");
            // Earlier pulls recorded their notes' versions without keeping them: the next pull lists them again.
            if (version < 7)
                db_.exec("INSERT INTO meta (key, value) VALUES ('notesBackfill', '1') "
                         "ON CONFLICT(key) DO UPDATE SET value = '1'");
            auto has = [&](const char* table) {
                Stmt st = db_.prepare("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
                st.bind(1, std::string(table));
                return st.step();
            };
            if (has("items") && version < 6)  // kVersion6 emptied it
                db_.exec("INSERT INTO item_fts(rowid, title, creators, publication, tags) "
                         "SELECT rowid, title, creatorsText, publication, tagsText FROM items;");
            if (!has("note_fts")) {
                db_.exec(kNoteSearch);
                db_.exec("INSERT INTO note_fts(rowid, text, comment, tags) SELECT rowid, text, comment, tags FROM annotations;");
            }
            db_.exec(kPluginChanges);  // version 8: plugin changes
            auto hasColumn = [&](const char* column) {
                Stmt st = db_.prepare("SELECT 1 FROM pragma_table_info('items') WHERE name = ?");
                st.bind(1, std::string(column));
                return st.step();
            };
            if (has("items") && version < 11) {  // version 9: sort keys for Title and Author; 11: numbers in order
                for (const char* column : {"titleKey", "authorKey"})
                    if (!hasColumn(column))
                        db_.exec(std::string("ALTER TABLE items ADD COLUMN ") + column + " TEXT NOT NULL DEFAULT '';");
                db_.exec("CREATE INDEX IF NOT EXISTS items_titlekey ON items(parentKey, titleKey);"
                         "CREATE INDEX IF NOT EXISTS items_authorkey ON items(parentKey, authorKey, titleKey);"
                         "DROP INDEX IF EXISTS items_year;"
                         "CREATE INDEX items_year ON items(parentKey, year DESC, titleKey);");
                std::vector<std::array<std::string, 3>> keys;
                {
                    Stmt st = db_.prepare("SELECT key, title, sortCreator FROM items");
                    while (st.step()) keys.push_back({st.text(0), listSortKey(st.text(1)), listSortKey(st.text(2))});
                }
                Stmt set = db_.prepare("UPDATE items SET titleKey = ?, authorKey = ? WHERE key = ?");
                for (const auto& k : keys) {
                    set.bind(1, k[1]).bind(2, k[2]).bind(3, k[0]).step();
                    set.reset();
                }
            }
            if (has("attachments") && version < 10) {  // version 10: attachment titles, each file's place
                Stmt st = db_.prepare("SELECT 1 FROM pragma_table_info('attachments') WHERE name = 'title'");
                if (!st.step()) db_.exec("ALTER TABLE attachments ADD COLUMN title TEXT NOT NULL DEFAULT '';");
                db_.exec("INSERT INTO meta (key, value) VALUES ('attachmentTitlesBackfill', '1') "
                         "ON CONFLICT(key) DO UPDATE SET value = '1'");
            }
            db_.exec("CREATE TABLE IF NOT EXISTS file_reading (attachmentKey TEXT PRIMARY KEY, location TEXT NOT NULL "
                     "DEFAULT '', progress REAL NOT NULL DEFAULT 0);");
            if (has("reading_state") && version < 10)  // the place so far was the item's: its last file's
                db_.exec("INSERT OR IGNORE INTO file_reading (attachmentKey, location, progress) SELECT attachmentKey, "
                         "location, progress FROM reading_state WHERE attachmentKey != ''");
            // version 12: group libraries. Every row so far is My Library's (lib 0).
            auto addColumn = [&](const char* table, const char* column, const char* type) {
                if (!has(table)) return;
                Stmt st = db_.prepare(std::string("SELECT 1 FROM pragma_table_info('") + table + "') WHERE name = ?");
                st.bind(1, std::string(column));
                if (!st.step()) db_.exec(std::string("ALTER TABLE ") + table + " ADD COLUMN " + column + " " + type + ";");
            };
            for (const char* table : {"items", "collections", "attachments", "annotations", "notes"})
                addColumn(table, "lib", "INTEGER NOT NULL DEFAULT 0");
            addColumn("annotations", "authorId", "INTEGER NOT NULL DEFAULT 0");
            addColumn("annotations", "authorName", "TEXT NOT NULL DEFAULT ''");
            addColumn("attachments", "relationKey", "TEXT NOT NULL DEFAULT ''");
            db_.exec(kLibraries);
            db_.exec(kScribbleDocs);
            db_.exec(kAttachmentTrashes);
            db_.exec(kLibraryTags);
            if (has("attachments"))
                db_.exec("CREATE INDEX IF NOT EXISTS attachments_relation ON attachments(relationKey) WHERE relationKey != '';");
            if (has("items")) db_.exec("CREATE INDEX IF NOT EXISTS items_lib ON items(lib, parentKey);");
            if (has("collections")) {
                db_.exec("CREATE INDEX IF NOT EXISTS collections_lib ON collections(lib, parentKey);");
                db_.exec("CREATE INDEX IF NOT EXISTS collections_parent ON collections(parentKey);");
            }
            if (has("items") && has("attachments") && version < 13) {
                Stmt hasScr = db_.prepare("SELECT 1 FROM attachments WHERE filename = 'Scribbles.pdf' LIMIT 1");
                if (hasScr.step()) {
                    db_.exec("DELETE FROM item_fts WHERE rowid IN (SELECT id FROM items WHERE itemType = 'attachment' "
                             "AND key IN (SELECT key FROM attachments WHERE filename = 'Scribbles.pdf'));");
                    db_.exec("DELETE FROM items WHERE itemType = 'attachment' "
                             "AND key IN (SELECT key FROM attachments WHERE filename = 'Scribbles.pdf');");
                    db_.exec(kReadableUpdate);
                }
            }
            db_.setUserVersion(kSchemaVersion);
            db_.exec("COMMIT");
            return;
        }
        if (version > 0) {
            // Older schemas are rebuilt: the database is a cache of Zotero and nothing local is
            // lost (no version before 2 ever uploaded or kept unsent work).
            log(LogLevel::Info, "library: schema %lld -> %lld, rebuilding the local copy", static_cast<long long>(version),
                static_cast<long long>(kSchemaVersion));
            std::vector<std::string> tables;
            {
                Stmt st = db_.prepare(
                    "SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' "
                    "AND name NOT LIKE 'item_fts_%' AND name NOT LIKE 'note_fts_%'");
                while (st.step()) tables.push_back(st.text(0));
            }
            for (const auto& t : tables) db_.exec("DROP TABLE IF EXISTS \"" + t + "\"");
        }
        db_.exec(kSchema);
        db_.exec(kNoteSearch);
        db_.exec(kPluginChanges);
        db_.exec(kLibraries);
        db_.exec(kScribbleDocs);
        db_.exec(kAttachmentTrashes);
        db_.exec(kLibraryTags);
        db_.exec("CREATE INDEX items_lib ON items(lib, parentKey);"
                 "CREATE INDEX collections_lib ON collections(lib, parentKey);");
        db_.setUserVersion(kSchemaVersion);
        db_.exec("COMMIT");
    } catch (...) {
        try {
            db_.exec("ROLLBACK");
        } catch (const DbError&) {
        }
        throw;
    }
}

Transaction Library::begin() { return Transaction(*this); }

void Library::touch(const std::string& itemKey) {
    if (itemKey.empty()) return;
    if (inTx_) pending_.insert(itemKey);
    else reindex(itemKey);
}

void Library::reindex(const std::string& itemKey) {
    Stmt del = db_.prepare("DELETE FROM item_fts WHERE rowid = (SELECT rowid FROM items WHERE key = ?)");
    del.bind(1, itemKey).step();
    Stmt ins = db_.prepare(
        "INSERT INTO item_fts(rowid, title, creators, publication, tags) "
        "SELECT i.rowid, i.title, i.creatorsText, i.publication, i.tagsText FROM items i WHERE i.key = ?");
    ins.bind(1, itemKey).step();
    Stmt readable = db_.prepare(kReadableUpdate + std::string("WHERE key = ?1"));
    readable.bind(1, itemKey).step();
}

std::string Library::itemOfAttachment(const std::string& attachmentKey) {
    // A standalone file is its own list entry.
    Stmt st = db_.prepare("SELECT CASE WHEN parentKey = '' THEN key ELSE parentKey END FROM attachments WHERE key = ?");
    st.bind(1, attachmentKey);
    return st.step() ? st.text(0) : std::string{};
}

void Library::upsertItem(const ItemRecord& r) {
    guarded([&] {
        json creators = json::array();
        std::string creatorsText;
        for (const auto& c : r.creators) {
            creators.push_back({{"first", c.first}, {"last", c.last}, {"name", c.name}, {"type", c.type}});
            for (const auto* part : {&c.first, &c.last, &c.name})
                if (!part->empty()) creatorsText += (creatorsText.empty() ? "" : " ") + *part;
        }
        Stmt st = db_.prepare(
            "INSERT INTO items (key, version, itemType, title, date, publication, parentKey, creators, collections, "
            "tags, dateAdded, dateModified, json, creatorsText, tagsText, year, sortCreator, titleKey, authorKey, lib) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
            "ON CONFLICT(key) DO UPDATE SET version=excluded.version, itemType=excluded.itemType, "
            "title=excluded.title, date=excluded.date, publication=excluded.publication, parentKey=excluded.parentKey, "
            "creators=excluded.creators, collections=excluded.collections, tags=excluded.tags, "
            "dateAdded=excluded.dateAdded, dateModified=excluded.dateModified, json=excluded.json, "
            "creatorsText=excluded.creatorsText, tagsText=excluded.tagsText, year=excluded.year, "
            "sortCreator=excluded.sortCreator, titleKey=excluded.titleKey, authorKey=excluded.authorKey");
        st.bind(1, r.key).bind(2, r.version).bind(3, r.itemType).bind(4, r.title).bind(5, r.date);
        st.bind(6, r.publication).bind(7, r.parentKey).bind(8, creators.dump());
        // Pending plugin changes on it are applied again below, to Zotero's lists (kept in its json).
        Stmt pending = db_.prepare("SELECT 1 FROM plugin_changes WHERE itemKey = ? AND state = 'pending'");
        pending.bind(1, r.key);
        const bool overlaid = pending.step();
        st.bind(9, json(r.collections).dump()).bind(10, json(r.tags).dump()).bind(11, r.dateAdded);
        st.bind(12, r.dateModified).bind(13, overlaid ? withBaseLists(r.json, r.tags, r.collections) : r.json);
        st.bind(14, creatorsText).bind(15, joined(r.tags));
        std::string sortCreator = r.sortCreator;
        if (sortCreator.empty() && !r.creators.empty())
            sortCreator = r.creators[0].last.empty() ? r.creators[0].name : r.creators[0].last;
        st.bind(16, r.year).bind(17, sortCreator).bind(18, listSortKey(r.title)).bind(19, listSortKey(sortCreator));
        st.bind(20, r.lib);
        st.step();
        Stmt clear = db_.prepare("DELETE FROM item_collections WHERE itemKey = ?");
        clear.bind(1, r.key).step();
        for (const auto& c : r.collections) {
            Stmt add = db_.prepare("INSERT OR IGNORE INTO item_collections (itemKey, collectionKey) VALUES (?, ?)");
            add.bind(1, r.key).bind(2, c).step();
        }
        if (overlaid) overlayPluginChanges(r.key);
        touch(r.key);
    });
}

void Library::upsertAttachment(const AttachmentRecord& r) {
    guarded([&] {
        const std::string oldParent = itemOfAttachment(r.key);
        Stmt st = db_.prepare(
            "INSERT INTO attachments (key, parentKey, contentType, filename, md5, linkMode, mtime, localPath, state, title, lib, relationKey) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(key) DO UPDATE SET parentKey=excluded.parentKey, "
            "contentType=excluded.contentType, filename=excluded.filename, md5=excluded.md5, "
            "linkMode=excluded.linkMode, mtime=excluded.mtime, localPath=excluded.localPath, state=excluded.state, "
            "title=excluded.title, relationKey=excluded.relationKey");
        st.bind(1, r.key).bind(2, r.parentKey).bind(3, r.contentType).bind(4, r.filename).bind(5, r.md5);
        st.bind(6, r.linkMode).bind(7, r.mtime).bind(8, r.localPath).bind(9, static_cast<int64_t>(r.state)).bind(10, r.title);
        st.bind(11, r.lib).bind(12, r.relationKey);
        st.step();
        const std::string entry = r.parentKey.empty() ? r.key : r.parentKey;
        if (!oldParent.empty() && oldParent != entry) touch(oldParent);
        touch(entry);
    });
}

void Library::upsertAnnotation(const AnnotationRecord& r) {
    guarded([&] {
        Stmt old = db_.prepare("SELECT parentKey FROM annotations WHERE key = ?");
        old.bind(1, r.key);
        const std::string oldAttachment = old.step() ? old.text(0) : std::string{};
        Stmt st = db_.prepare(
            std::string("INSERT INTO annotations (") + kAnnotationColumns +
            ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(key) DO UPDATE SET parentKey=excluded.parentKey, "
            "type=excluded.type, text=excluded.text, comment=excluded.comment, color=excluded.color, "
            "pageLabel=excluded.pageLabel, sortIndex=excluded.sortIndex, position=excluded.position, "
            "tags=excluded.tags, version=excluded.version, dirty=excluded.dirty, conflict=excluded.conflict, "
            "createdHere=excluded.createdHere, json=excluded.json, dateModified=excluded.dateModified, "
            "deletedHere=excluded.deletedHere, localOnly=excluded.localOnly, conflictOf=excluded.conflictOf, "
            "authorId=excluded.authorId, authorName=excluded.authorName");
        st.bind(1, r.key).bind(2, r.parentKey).bind(3, r.type).bind(4, r.text).bind(5, r.comment);
        st.bind(6, r.color).bind(7, r.pageLabel).bind(8, r.sortIndex).bind(9, r.position);
        st.bind(10, json(r.tags).dump()).bind(11, r.version).bind(12, int64_t{r.dirty});
        st.bind(13, int64_t{r.conflict}).bind(14, int64_t{r.createdHere}).bind(15, r.json.empty() ? "{}" : r.json);
        st.bind(16, r.dateModified).bind(17, int64_t{r.deletedHere}).bind(18, int64_t{r.localOnly});
        st.bind(19, r.conflictOf).bind(20, r.lib).bind(21, r.authorId).bind(22, r.authorName);
        st.step();
        if (!oldAttachment.empty() && oldAttachment != r.parentKey) touch(itemOfAttachment(oldAttachment));
        touch(itemOfAttachment(r.parentKey));
    });
}

void Library::upsertNote(const NoteRecord& r) {
    guarded([&] {
        Stmt st = db_.prepare(
            "INSERT INTO notes (key, parentKey, html, version, json, dateModified, createdBy, lib) VALUES (?,?,?,?,?,?,?,?) "
            "ON CONFLICT(key) DO UPDATE SET parentKey=excluded.parentKey, html=excluded.html, version=excluded.version, "
            "json=excluded.json, dateModified=excluded.dateModified, "
            "createdBy=CASE WHEN excluded.createdBy = '' THEN notes.createdBy ELSE excluded.createdBy END");
        st.bind(1, r.key).bind(2, r.parentKey).bind(3, r.html).bind(4, r.version);
        st.bind(5, r.json.empty() ? "{}" : r.json).bind(6, r.dateModified).bind(7, r.createdBy).bind(8, r.lib);
        st.step();
    });
}

namespace {
const char* kNoteColumns = "key, parentKey, html, version, json, dateModified, createdBy, lib";
// Hidden while a plugin's deletion of it is still to be sent.
const char* kNoteNotDeleted =
    " AND NOT EXISTS (SELECT 1 FROM plugin_changes p WHERE p.itemKey = notes.key AND p.kind = 'deleteNote' "
    "AND p.state = 'pending')";
NoteRecord readNote(Stmt& st) {
    NoteRecord n;
    n.key = st.text(0);
    n.parentKey = st.text(1);
    n.html = st.text(2);
    n.version = st.integer(3);
    n.json = st.text(4);
    n.dateModified = st.text(5);
    n.createdBy = st.text(6);
    n.lib = st.integer(7);
    return n;
}
}  // namespace

std::optional<NoteRecord> Library::note(const std::string& key) {
    return guarded([&]() -> std::optional<NoteRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kNoteColumns + " FROM notes WHERE key = ?" + kNoteNotDeleted);
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return readNote(st);
    });
}

std::optional<NoteRecord> Library::zoteroNote(const std::string& key) {
    return guarded([&]() -> std::optional<NoteRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kNoteColumns + " FROM notes WHERE key = ?");
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return readNote(st);
    });
}

std::vector<NoteRecord> Library::notes(const std::string& itemKey) {
    return guarded([&] {
        std::vector<NoteRecord> out;
        Stmt st = db_.prepare(std::string("SELECT ") + kNoteColumns + " FROM notes WHERE parentKey = ?" + kNoteNotDeleted +
                              " ORDER BY key");
        st.bind(1, itemKey);
        while (st.step()) out.push_back(readNote(st));
        return out;
    });
}

void Library::upsertCollection(const CollectionRecord& r) {
    guarded([&] {
        Stmt st = db_.prepare(
            "INSERT INTO collections (key, name, parentKey, version, lib) VALUES (?,?,?,?,?) ON CONFLICT(key) DO UPDATE SET "
            "name=excluded.name, parentKey=excluded.parentKey, version=excluded.version");
        st.bind(1, r.key).bind(2, r.name).bind(3, r.parentKey).bind(4, r.version).bind(5, r.lib).step();
    });
}

void Library::removeObject(const std::string& type, const std::string& key) {
    guarded([&] {
        if (type == "item" || type == "note") {
            // Plugin changes still to be sent to it (or adding a note to it) can't be any more.
            std::vector<PluginChange> stale;
            Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns +
                                  " FROM plugin_changes WHERE state = 'pending' AND (itemKey = ?1 OR "
                                  "(kind = 'addNote' AND parentKey = ?1)) ORDER BY seq DESC");
            st.bind(1, key);
            while (st.step()) stale.push_back(readChange(st));
            for (const auto& c : stale) {
                auto now = pluginChange(c.id);
                if (!now || now->state != PluginChange::State::Pending) continue;
                // Its own removal (a trash, a note deletion) has happened: that one is done.
                const bool removal = c.itemKey == key && ((type == "item" && c.kind == PluginChange::Kind::Trash) ||
                                                          (type == "note" && c.kind == PluginChange::Kind::DeleteNote));
                bool allowed = true;  // a note deletion: only of a note the same plugin added
                if (removal && c.kind == PluginChange::Kind::DeleteNote) {
                    Stmt by = db_.prepare("SELECT createdBy FROM notes WHERE key = ?");
                    by.bind(1, key);
                    allowed = by.step() && !by.text(0).empty() && by.text(0) == c.pluginId;
                }
                if (removal && !allowed) {
                    withdrawPluginChange(c, PluginChange::State::Refused, "Only a note the plugin added can be deleted.");
                    continue;
                }
                if (removal) {
                    const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count();
                    Stmt done = db_.prepare("UPDATE plugin_changes SET state = 'sent', message = '', sentMs = ? WHERE id = ?");
                    done.bind(1, ms).bind(2, c.id).step();
                    continue;
                }
                withdrawPluginChange(c, PluginChange::State::Refused, "It was deleted in Zotero.",
                                     "It was deleted in Zotero.");
            }
        }
        Stmt ver = db_.prepare("DELETE FROM object_versions WHERE key = ?");
        ver.bind(1, key).step();
        if (type == "item") {
            pending_.erase(key);
            Stmt fts = db_.prepare("DELETE FROM item_fts WHERE rowid = (SELECT rowid FROM items WHERE key = ?)");
            fts.bind(1, key).step();
            Stmt links = db_.prepare("DELETE FROM item_collections WHERE itemKey = ?");
            links.bind(1, key).step();
            Stmt st = db_.prepare("DELETE FROM items WHERE key = ?");
            st.bind(1, key).step();
            // Its files go from the Kindle too (deleted or trashed in Zotero). The attachment rows
            // stay until Zotero deletes them, so an item restored from the trash downloads again.
            Stmt kids = db_.prepare("SELECT key, localPath FROM attachments WHERE parentKey = ? AND localPath != ''");
            kids.bind(1, key);
            std::vector<std::pair<std::string, std::string>> copies;
            while (kids.step()) copies.emplace_back(kids.text(0), kids.text(1));
            for (const auto& [att, localPath] : copies) {
                deleteDownloadedCopy(att, localPath);
                Stmt remote = db_.prepare("UPDATE attachments SET state = ?, localPath = '' WHERE key = ?");
                remote.bind(1, static_cast<int64_t>(AttachmentRecord::State::Remote)).bind(2, att).step();
            }
        } else if (type == "attachment") {
            const std::string parent = itemOfAttachment(key);
            Stmt file = db_.prepare("SELECT localPath FROM attachments WHERE key = ?");
            file.bind(1, key);
            if (file.step()) deleteDownloadedCopy(key, file.text(0));  // else nothing could find it again
            Stmt st = db_.prepare("DELETE FROM attachments WHERE key = ?");
            st.bind(1, key).step();
            touch(parent);
        } else if (type == "annotation") {
            Stmt old = db_.prepare("SELECT parentKey FROM annotations WHERE key = ?");
            old.bind(1, key);
            const std::string attachment = old.step() ? old.text(0) : std::string{};
            Stmt st = db_.prepare("DELETE FROM annotations WHERE key = ?");
            st.bind(1, key).step();
            touch(itemOfAttachment(attachment));
        } else if (type == "note") {
            Stmt st = db_.prepare("DELETE FROM notes WHERE key = ?");
            st.bind(1, key).step();
        } else if (type == "collection") {
            Stmt links = db_.prepare("DELETE FROM item_collections WHERE collectionKey = ?");
            links.bind(1, key).step();
            Stmt st = db_.prepare("DELETE FROM collections WHERE key = ?");
            st.bind(1, key).step();
        }
    });
}

std::string Library::meta(const std::string& key) {
    Stmt st = db_.prepare("SELECT value FROM meta WHERE key = ?");
    st.bind(1, key);
    return st.step() ? st.text(0) : std::string{};
}

void Library::setMeta(const std::string& key, const std::string& value) {
    Stmt st = db_.prepare("INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value=excluded.value");
    st.bind(1, key).bind(2, value).step();
}

std::string Library::metaValue(const std::string& key) {
    return guarded([&] { return meta(key); });
}

void Library::setMetaValue(const std::string& key, const std::string& value) {
    guarded([&] { setMeta(key, value); });
}

int64_t Library::libraryVersion() {
    return guarded([&] {
        const std::string v = meta("libraryVersion");
        return v.empty() ? int64_t{0} : std::stoll(v);
    });
}

void Library::setLibraryVersion(int64_t v) {
    guarded([&] { setMeta("libraryVersion", std::to_string(v)); });
}

int64_t Library::groupColumn(int64_t lib, const char* column) {
    Stmt st = db_.prepare(std::string("SELECT ") + column + " FROM libraries WHERE id = ?");
    st.bind(1, lib);
    return st.step() ? st.integer(0) : int64_t{0};
}

void Library::setGroupColumn(int64_t lib, const char* column, int64_t value) {
    db_.exec("INSERT OR IGNORE INTO libraries (id) VALUES (" + std::to_string(lib) + ")");
    Stmt st = db_.prepare(std::string("UPDATE libraries SET ") + column + " = ? WHERE id = ?");
    st.bind(1, value).bind(2, lib).step();
}

int64_t Library::libraryVersion(int64_t lib) {
    if (lib == kMyLibrary) return libraryVersion();
    return guarded([&] { return groupColumn(lib, "libraryVersion"); });
}

void Library::setLibraryVersion(int64_t lib, int64_t v) {
    if (lib == kMyLibrary) return setLibraryVersion(v);
    guarded([&] { setGroupColumn(lib, "libraryVersion", v); });
}

bool Library::backfillPending(int64_t lib, const std::string& name) {
    if (name != "notes" && name != "attachmentTitles") return false;
    if (lib == kMyLibrary) return metaValue(name + "Backfill") == "1";
    return guarded([&] { return groupColumn(lib, name == "notes" ? "notesBackfill" : "attachmentTitlesBackfill") != 0; });
}

void Library::clearBackfill(int64_t lib, const std::string& name) {
    if (name != "notes" && name != "attachmentTitles") return;
    if (lib == kMyLibrary) return setMetaValue(name + "Backfill", "0");
    guarded([&] { setGroupColumn(lib, name == "notes" ? "notesBackfill" : "attachmentTitlesBackfill", 0); });
}

int64_t Library::annotationsVersion(int64_t lib) {
    if (lib == kMyLibrary) return annotationsVersion();
    return guarded([&] { return groupColumn(lib, "annotationsVersion"); });
}

void Library::setAnnotationsVersion(int64_t lib, int64_t v) {
    if (lib == kMyLibrary) return setAnnotationsVersion(v);
    guarded([&] { setGroupColumn(lib, "annotationsVersion", v); });
}

bool Library::allAnnotationsOffline() {
    return guarded([&] { return meta("allAnnotationsOffline") == "1"; });
}

void Library::setAllAnnotationsOffline(bool on) {
    guarded([&] {
        setMeta("allAnnotationsOffline", on ? "1" : "0");
        if (!on) {
            setMeta("annotationsVersion", "0");
            db_.exec("UPDATE libraries SET annotationsVersion = 0");
        }
    });
}

int64_t Library::annotationsVersion() {
    return guarded([&] {
        const std::string v = meta("annotationsVersion");
        return v.empty() ? int64_t{0} : std::stoll(v);
    });
}

void Library::setAnnotationsVersion(int64_t v) {
    guarded([&] { setMeta("annotationsVersion", std::to_string(v)); });
}

void Library::trackAttachment(const std::string& key) {
    guarded([&] {
        Stmt st = db_.prepare("INSERT OR IGNORE INTO tracked_attachments (key) VALUES (?)");
        st.bind(1, key).step();
    });
}

bool Library::isTracked(const std::string& key) {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT 1 FROM tracked_attachments WHERE key = ?");
        st.bind(1, key);
        return st.step();
    });
}

std::vector<std::string> Library::trackedAttachments() {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT key FROM tracked_attachments ORDER BY key");
        std::vector<std::string> out;
        while (st.step()) out.push_back(st.text(0));
        return out;
    });
}

void Library::dropUntrackedAnnotations() {
    guarded([&] {
        Stmt keys = db_.prepare(
            "SELECT key FROM annotations WHERE dirty = 0 AND conflict = 0 "
            "AND parentKey NOT IN (SELECT key FROM tracked_attachments)");
        std::vector<std::string> drop;
        while (keys.step()) drop.push_back(keys.text(0));
        for (const auto& k : drop) removeObject("annotation", k);
    });
}

LibraryStats Library::stats() {
    return guarded([&] {
        Stmt st = db_.prepare(
            "SELECT (SELECT count(*) FROM items), (SELECT count(*) FROM attachments), (SELECT count(*) FROM annotations WHERE deletedHere = 0), "
            "(SELECT count(*) FROM collections), (SELECT count(*) FROM annotations WHERE conflict = 1), "
            "(SELECT count(*) FROM annotations WHERE dirty = 1 AND conflict = 0)");
        st.step();
        return LibraryStats{st.integer(0), st.integer(1), st.integer(2), st.integer(3), st.integer(4), st.integer(5)};
    });
}

void Library::forEachItemData(const std::function<void(const std::string&, const std::string&)>& fn) {
    guarded([&] {
        Stmt st = db_.prepare("SELECT key, json FROM items WHERE parentKey = ''" + notTrashed("items.key") + shownLib("items."));
        while (st.step()) fn(st.text(0), st.text(1));
    });
}

int64_t Library::dataVersion() {
    return guarded([&] {
        Stmt st = db_.prepare("PRAGMA data_version");
        return st.step() ? st.integer(0) : int64_t{0};
    });
}

std::vector<ItemRecord> Library::recentItems(int limit) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kItemColumns +
                              " FROM items WHERE parentKey = ''" + notTrashed("items.key") + shownLib("items.") +
                              " ORDER BY dateAdded DESC LIMIT ?");
        st.bind(1, int64_t{limit});
        return readItems(st);
    });
}

std::vector<ItemRecord> Library::itemsInCollection(const std::string& key) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kItemColumns +
                              " FROM item_collections c JOIN items ON items.key = c.itemKey WHERE c.collectionKey = ?" +
                              notTrashed("items.key") + shownLib("items.") + " ORDER BY items.title COLLATE NOCASE");
        st.bind(1, key);
        return readItems(st);
    });
}

std::vector<CollectionRecord> Library::collections() {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT key, name, parentKey, version, lib FROM collections WHERE 1" + shownLib("") +
                              " ORDER BY name COLLATE NOCASE");
        std::vector<CollectionRecord> out;
        while (st.step()) out.push_back({st.text(0), st.text(1), st.text(2), st.integer(3), st.integer(4)});
        return out;
    });
}

std::vector<ItemRecord> Library::search(const std::string& query, int limit) {
    const std::string fts = ftsQuery(query);
    if (fts.empty()) return {};
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kItemColumns +
                              " FROM item_fts JOIN items ON items.rowid = item_fts.rowid WHERE item_fts MATCH ?" +
                              notTrashed("items.key") + shownLib("items.") + " ORDER BY rank LIMIT ?");
        st.bind(1, fts).bind(2, int64_t{limit});
        return readItems(st);
    });
}

std::vector<AnnotationRecord> Library::annotationsFor(const std::string& attachmentKey) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAnnotationColumns +
                              " FROM annotations WHERE parentKey = ? AND deletedHere = 0 ORDER BY sortIndex, key");
        st.bind(1, attachmentKey);
        return readAnnotations(st);
    });
}

namespace {
// " AND <column> = <lib>" unless lib is kAllLibraries.
std::string inLib(int64_t lib, const char* column = "lib") {
    return lib == kAllLibraries ? std::string() : std::string(" AND ") + column + " = " + std::to_string(lib);
}
}  // namespace

std::vector<AnnotationRecord> Library::dirtyAnnotations(int64_t lib) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAnnotationColumns +
                              " FROM annotations WHERE dirty = 1 AND deletedHere = 0" + inLib(lib) + " ORDER BY parentKey, sortIndex");
        return readAnnotations(st);
    });
}

std::vector<AttachmentRecord> Library::readableAttachments(const std::string& itemKey) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAttachmentColumns +
                              " FROM attachments WHERE (parentKey = ? OR (key = ? AND parentKey = '')) AND " + readableFile() +
                              " ORDER BY key");
        st.bind(1, itemKey).bind(2, itemKey);
        return readAttachments(st);
    });
}

std::optional<AttachmentRecord> Library::attachment(const std::string& key) {
    return guarded([&]() -> std::optional<AttachmentRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kAttachmentColumns + " FROM attachments WHERE key = ?");
        st.bind(1, key);
        auto v = readAttachments(st);
        if (v.empty()) return std::nullopt;
        return v[0];
    });
}

std::vector<AttachmentRecord> Library::attachmentsOf(const std::string& itemKey) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAttachmentColumns + " FROM attachments WHERE parentKey = ? ORDER BY key");
        st.bind(1, itemKey);
        return readAttachments(st);
    });
}

std::optional<AnnotationRecord> Library::annotation(const std::string& key) {
    return guarded([&]() -> std::optional<AnnotationRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kAnnotationColumns + " FROM annotations WHERE key = ?");
        st.bind(1, key);
        auto v = readAnnotations(st);
        if (v.empty()) return std::nullopt;
        return v[0];
    });
}

int64_t Library::objectVersion(const std::string& key) {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT version FROM object_versions WHERE key = ?");
        st.bind(1, key);
        return st.step() ? st.integer(0) : int64_t{0};
    });
}

void Library::setObjectVersion(const std::string& key, int64_t version) {
    guarded([&] {
        Stmt st = db_.prepare(
            "INSERT INTO object_versions (key, version) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET version=excluded.version");
        st.bind(1, key).bind(2, version).step();
    });
}

}  // namespace zk

// ---- Screens -------------------------------------------------------------------------------

namespace zk {

namespace {

const char* kRowColumns =
    "i.key, i.title, i.creators, i.year, i.readableKey, i.readableType, coalesce(a.state, 0), "
    "coalesce(rs.progress, -1), i.itemType, i.tags, coalesce(m.read, -1), coalesce(m.tag, ''), "
    "(SELECT count(*) FROM attachments f WHERE f.parentKey = i.key AND f.contentType IN ('application/epub+zip', "
    "'application/pdf', 'text/html') AND f.linkMode NOT IN ('linked_file', 'linked_url') "
    "AND f.filename != 'Scribbles.pdf'), i.lib, i.publication";
const char* kRowJoins =
    " LEFT JOIN attachments a ON a.key = i.readableKey LEFT JOIN reading_state rs ON rs.itemKey = i.key "
    "LEFT JOIN read_marks m ON m.itemKey = i.key ";

// Read: a mark made on the Kindle for the read tag (still to be sent) wins over the item's tags.
bool isReadNow(const std::vector<std::string>& tags, bool marked, bool markRead, const std::string& markTag,
               const std::string& readTag) {
    if (marked && markTag == readTag) return markRead;
    return std::find(tags.begin(), tags.end(), readTag) != tags.end();
}

// The year of "1962" or "2017-06-12"; 0 if it doesn't start with four digits.
int yearOf(const std::string& s) {
    if (s.size() < 4) return 0;
    int y = 0;
    for (int i = 0; i < 4; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
        y = y * 10 + (s[i] - '0');
    }
    return y;
}

std::vector<ItemRow> readRows(Stmt& st, const std::string& readTag) {
    std::vector<ItemRow> out;
    while (st.step()) {
        ItemRecord rec;
        rec.year = st.text(3);
        auto creators = json::parse(st.text(2), nullptr, false);
        if (creators.is_array())
            for (const auto& c : creators)
                rec.creators.push_back({c.value("first", ""), c.value("last", ""), c.value("name", ""), c.value("type", "")});
        ItemRow r;
        r.key = st.text(0);
        r.title = st.text(1);
        r.byline = byline(rec);
        r.attachmentKey = st.text(4);
        r.badge = st.text(5);
        r.fileState = static_cast<AttachmentRecord::State>(st.integer(6));
        r.progress = st.real(7);
        r.itemType = st.text(8);
        r.read = isReadNow(strings(st.text(9)), st.integer(10) >= 0, st.integer(10) == 1, st.text(11), readTag);
        r.files = static_cast<int>(st.integer(12));
        r.lib = st.integer(13);
        r.publication = st.text(14);
        r.year = yearOf(rec.year);
        out.push_back(std::move(r));
    }
    return out;
}

// WHERE clause and bindings shared by rows() and countRows().
struct Where {
    std::string sql;
    std::vector<std::string> args;
};

Where whereOf(const ListQuery& q, const std::string& readTag) {
    Where w{" WHERE i.parentKey = ''" + notTrashed("i.key") + shownLib("i."), {}};
    if (q.lib != kAllLibraries) w.sql += " AND i.lib = " + std::to_string(q.lib);
    switch (q.type) {
        case TypeFilter::WithFile: w.sql += " AND i.readableType != ''"; break;
        case TypeFilter::Epub: w.sql += " AND i.readableType = 'EPUB'"; break;
        case TypeFilter::Pdf: w.sql += " AND i.readableType = 'PDF'"; break;
        case TypeFilter::Web: w.sql += " AND i.readableType = 'WEB'"; break;
        case TypeFilter::Any: break;
    }
    if (q.read != ReadFilter::Any) {  // as isReadNow()
        w.sql += std::string(q.read == ReadFilter::Unread ? " AND NOT" : " AND") +
                 " coalesce((SELECT r.read FROM read_marks r WHERE r.itemKey = i.key AND r.tag = ?), "
                 "EXISTS (SELECT 1 FROM json_each(i.tags) WHERE value = ?))";
        w.args.push_back(readTag);
        w.args.push_back(readTag);
    }
    if (q.downloaded)  // any of its files
        w.sql += " AND EXISTS (SELECT 1 FROM attachments d WHERE (d.parentKey = i.key OR d.key = i.key) AND d.state = " +
                 std::to_string(static_cast<int>(AttachmentRecord::State::Local)) +
                 " AND " + readableFile("d.") + ")";
    if (!q.tag.empty()) {
        w.sql += " AND EXISTS (SELECT 1 FROM json_each(i.tags) WHERE value = ?)";
        w.args.push_back(q.tag);
    }
    if (!q.collectionKey.empty()) {
        w.sql += " AND i.key IN (SELECT itemKey FROM item_collections WHERE collectionKey = ?)";
        w.args.push_back(q.collectionKey);
    }
    return w;
}

const char* orderOf(SortBy s) {
    switch (s) {
        case SortBy::Title: return " ORDER BY i.titleKey, i.key";
        case SortBy::Author: return " ORDER BY i.authorKey, i.titleKey, i.key";
        case SortBy::Year: return " ORDER BY i.year DESC, i.titleKey, i.key";
        case SortBy::Recent: case SortBy::Added: break;
    }
    return " ORDER BY i.dateAdded DESC, i.key";
}

// What sectionCounts() groups by, in orderOf()'s order; "" when the sort has no sections.
std::string sectionOf(SortBy s) {
    switch (s) {
        case SortBy::Title: return "substr(i.titleKey, 1, 2) ORDER BY 1";
        case SortBy::Author: return "substr(i.authorKey, 1, 2) ORDER BY 1";
        case SortBy::Year: return "i.year ORDER BY 1 DESC";
        case SortBy::Added: return "substr(i.dateAdded, 1, 7) ORDER BY 1 DESC";
        case SortBy::Recent: break;
    }
    return "";
}

}  // namespace

std::string byline(const ItemRecord& r) {
    auto nameOf = [](const Creator& c) { return c.last.empty() ? c.name : c.last; };
    std::string who;
    if (r.creators.size() == 1) who = nameOf(r.creators[0]);
    else if (r.creators.size() == 2) who = nameOf(r.creators[0]) + ", " + nameOf(r.creators[1]);
    else if (r.creators.size() > 2) who = nameOf(r.creators[0]) + " et al.";
    if (who.empty()) return r.year;
    return r.year.empty() ? who : who + " · " + r.year;
}

std::vector<ItemRow> Library::rows(const ListQuery& q) {
    return guarded([&] {
        Where w = whereOf(q, readTag());
        Stmt st = db_.prepare(std::string("SELECT ") + kRowColumns + " FROM items i" + kRowJoins + w.sql + orderOf(q.sort) +
                              " LIMIT ? OFFSET ?");
        int n = 1;
        for (const auto& a : w.args) st.bind(n++, a);
        st.bind(n, int64_t{q.limit});
        st.bind(n + 1, int64_t{q.offset});
        return readRows(st, readTag());
    });
}

int64_t Library::countRows(const ListQuery& q) {
    return guarded([&] {
        Where w = whereOf(q, readTag());
        Stmt st = db_.prepare("SELECT count(*) FROM items i" + w.sql);
        int n = 1;
        for (const auto& a : w.args) st.bind(n++, a);
        st.step();
        return st.integer(0);
    });
}

std::vector<SectionCount> Library::sectionCounts(const ListQuery& q) {
    const std::string by = sectionOf(q.sort);
    if (by.empty()) return {};
    return guarded([&] {
        Where w = whereOf(q, readTag());
        const std::string group = by.substr(0, by.find(" ORDER BY"));
        Stmt st = db_.prepare("SELECT " + group + ", count(*) FROM items i" + w.sql + " GROUP BY 1" + by.substr(group.size()));
        int n = 1;
        for (const auto& a : w.args) st.bind(n++, a);
        std::vector<SectionCount> out;
        while (st.step()) out.push_back({st.text(0), st.integer(1)});
        return out;
    });
}

std::vector<ItemRow> Library::searchRows(const std::string& query, int offset, int limit, const std::string& collectionKey) {
    const std::string fts = ftsQuery(query);
    if (fts.empty()) return {};
    return guarded([&] {
        // In a collection: its items and those of its subcollections, at any depth.
        const std::string inCollection =
            collectionKey.empty()
                ? ""
                : " AND i.key IN (SELECT itemKey FROM item_collections WHERE collectionKey IN ("
                  "WITH RECURSIVE sub(key) AS (SELECT ?4 UNION SELECT c.key FROM collections c JOIN sub ON c.parentKey = sub.key) "
                  "SELECT key FROM sub))";
        Stmt st = db_.prepare(std::string("SELECT ") + kRowColumns + " FROM item_fts JOIN items i ON i.id = item_fts.rowid" +
                              kRowJoins + " WHERE item_fts MATCH ?1 AND i.parentKey = ''" + notTrashed("i.key") + shownLib("i.") + inCollection +
                              " ORDER BY rank LIMIT ?2 OFFSET ?3");
        st.bind(1, fts).bind(2, int64_t{limit}).bind(3, int64_t{offset});
        if (!collectionKey.empty()) st.bind(4, collectionKey);
        return readRows(st, readTag());
    });
}

std::vector<std::string> Library::recentSearches() {
    return guarded([&] { return strings(meta("recentSearches")); });
}

void Library::rememberSearch(const std::string& query) {
    if (query.find_first_not_of(" \t") == std::string::npos) return;
    guarded([&] {
        std::vector<std::string> list = strings(meta("recentSearches"));
        list.erase(std::remove(list.begin(), list.end(), query), list.end());
        list.insert(list.begin(), query);
        if (list.size() > kRecentSearches) list.resize(kRecentSearches);
        setMeta("recentSearches", json(list).dump());
    });
}

void Library::clearRecentSearches() {
    guarded([&] { setMeta("recentSearches", "[]"); });
}

std::vector<std::string> Library::recentAnnotationTags() {
    return guarded([&] { return strings(meta("recentAnnotationTags")); });
}

void Library::rememberAnnotationTag(const std::string& tag) {
    if (tag.empty()) return;
    guarded([&] {
        std::vector<std::string> list = strings(meta("recentAnnotationTags"));
        list.erase(std::remove(list.begin(), list.end(), tag), list.end());
        list.insert(list.begin(), tag);
        if (list.size() > kRecentAnnotationTags) list.resize(kRecentAnnotationTags);
        setMeta("recentAnnotationTags", json(list).dump());
    });
}

std::vector<std::pair<std::string, int64_t>> Library::annotationTags(const std::string& attachmentKey) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT t.value, count(*) FROM annotations n, json_each(n.tags) t "
                                          "WHERE n.deletedHere = 0") + shownLib("n.") +
                              (attachmentKey.empty() ? "" : " AND n.parentKey = ?") + " GROUP BY t.value ORDER BY 2 DESC, 1");
        if (!attachmentKey.empty()) st.bind(1, attachmentKey);
        std::vector<std::pair<std::string, int64_t>> out;
        while (st.step()) out.emplace_back(st.text(0), st.integer(1));
        return out;
    });
}

std::optional<ItemRow> Library::rowFor(const std::string& itemKey) {
    return guarded([&]() -> std::optional<ItemRow> {
        Stmt st = db_.prepare(std::string("SELECT ") + kRowColumns + " FROM items i" + kRowJoins + " WHERE i.key = ?" +
                              notTrashed("i.key") + shownLib("i."));
        st.bind(1, itemKey);
        auto rows = readRows(st, readTag());
        if (rows.empty()) return std::nullopt;
        return rows[0];
    });
}

std::optional<ItemRow> Library::rowFor(const std::string& itemKey, const std::string& attachmentKey) {
    auto row = rowFor(itemKey);
    if (!row) return std::nullopt;
    for (const auto& a : readableAttachments(itemKey))
        if (a.key == attachmentKey) {
            row->attachmentKey = a.key;
            row->badge = fileLabel(a.contentType);
            row->fileState = a.state;
            row->exactFile = true;
        }
    return row;
}

std::vector<FileChoice> Library::fileChoices(const std::string& itemKey) {
    std::vector<FileChoice> out;
    const auto rs = readingState(itemKey);
    for (auto& a : readableAttachments(itemKey)) {
        FileChoice c;
        c.title = !a.title.empty() ? a.title : !a.filename.empty() ? a.filename : "Untitled";
        c.onKindle = a.state == AttachmentRecord::State::Local;
        c.lastRead = rs && rs->openedMs > 0 && rs->attachmentKey == a.key;
        c.progress = guarded([&] {
            Stmt st = db_.prepare("SELECT progress FROM file_reading WHERE attachmentKey = ?");
            st.bind(1, a.key);
            return st.step() ? st.real(0) : -1.0;
        });
        c.attachment = std::move(a);
        out.push_back(std::move(c));
    }
    // The one read last, then EPUB, PDF, web snapshot (as rows pick their file), then by key.
    std::stable_sort(out.begin(), out.end(), [](const FileChoice& a, const FileChoice& b) {
        if (a.lastRead != b.lastRead) return a.lastRead;
        return readableRank(a.attachment.contentType) < readableRank(b.attachment.contentType);
    });
    return out;
}

std::optional<ItemDetails> Library::details(const std::string& itemKey) {
    std::optional<ItemRecord> item = this->item(itemKey);
    if (!item) return std::nullopt;
    ItemDetails d;
    d.item = std::move(*item);
    if (auto j = json::parse(d.item.json, nullptr, false); j.is_object() && j.contains("abstractNote") &&
                                                            j["abstractNote"].is_string())
        d.abstract = j["abstractNote"].get<std::string>();
    // Collection paths, parent first.
    std::map<std::string, CollectionRecord> all;
    for (auto& c : collections()) all[c.key] = c;
    for (const auto& key : d.item.collections) {
        std::string path;
        std::set<std::string> visited;
        for (auto it = all.find(key); it != all.end() && visited.insert(it->first).second; it = all.find(it->second.parentKey)) {
            path = path.empty() ? it->second.name : it->second.name + " › " + path;
            if (it->second.parentKey.empty()) break;
        }
        if (!path.empty()) {
            const auto& col = all.at(key);
            d.collections.push_back({col.key, col.name, path, col.lib});
        }
    }
    std::sort(d.collections.begin(), d.collections.end(),
              [](const ItemDetails::CollectionRef& a, const ItemDetails::CollectionRef& b) { return a.path < b.path; });
    for (const auto& c : d.collections) d.collectionPaths.push_back(c.path);
    // A lone file is its own attachment; include companion Scribbles.pdf linked via dc:relation too.
    std::vector<AttachmentRecord> atts = attachmentsOf(itemKey);
    if (auto self = attachment(itemKey)) atts.insert(atts.begin(), *self);
    if (auto sc = scribbleAttachmentFor(itemKey)) {
        const bool already = std::any_of(atts.begin(), atts.end(), [&](const AttachmentRecord& a) { return a.key == sc->key; });
        if (!already) atts.push_back(*sc);
    }
    auto rank = [](const AttachmentRecord& a) {
        if (a.linkMode == "linked_file") return 4;
        return readableRank(a.contentType);
    };
    std::stable_sort(atts.begin(), atts.end(), [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
    for (auto& a : atts) {
        ItemDetails::File f;
        std::error_code ec;
        f.onKindle = a.state == AttachmentRecord::State::Local && !a.localPath.empty() &&
                     std::filesystem::exists(a.localPath, ec);
        if (f.onKindle && isWebSnapshot(a.contentType)) {  // the page and its files
            for (auto it = std::filesystem::recursive_directory_iterator(std::filesystem::path(a.localPath).parent_path(), ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
                if (it->is_regular_file(ec)) f.bytes += static_cast<int64_t>(it->file_size(ec));
        } else if (f.onKindle) {
            f.bytes = static_cast<int64_t>(std::filesystem::file_size(a.localPath, ec));
        }
        f.highlights = static_cast<int>(annotationsFor(a.key).size());
        f.progress = guarded([&] {
            Stmt st = db_.prepare("SELECT progress FROM file_reading WHERE attachmentKey = ?");
            st.bind(1, a.key);
            return st.step() ? st.real(0) : -1.0;
        });
        f.attachment = std::move(a);
        d.files.push_back(std::move(f));
    }
    if (auto rs = readingState(itemKey); rs && rs->openedMs > 0) d.progress = rs->progress;
    d.read = isRead(itemKey);
    return d;
}

namespace {
ReadingPosition readPosition(const Stmt& st) {
    ReadingPosition p;
    p.attachmentKey = st.text(0);
    p.remote = st.text(1);
    p.remoteVersion = st.integer(2);
    p.local = st.text(3);
    p.dirty = st.integer(4) != 0;
    p.remoteNew = st.integer(5) != 0;
    p.lastSent = st.text(6);
    return p;
}
constexpr const char* kPositionColumns = "attachmentKey, remote, remoteVersion, local, dirty, remoteNew, lastSent";
}  // namespace

std::optional<ReadingPosition> Library::readingPosition(const std::string& key) {
    return guarded([&]() -> std::optional<ReadingPosition> {
        Stmt st = db_.prepare(std::string("SELECT ") + kPositionColumns + " FROM reading_positions WHERE attachmentKey = ?");
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return readPosition(st);
    });
}

void Library::setLocalPosition(const std::string& key, const std::string& value) {
    guarded([&] {
        // To send whenever it differs from what Zotero has, unless the reader still has to ask.
        Stmt st = db_.prepare(
            "INSERT INTO reading_positions (attachmentKey, local, dirty) VALUES (?1, ?2, 1) "
            "ON CONFLICT(attachmentKey) DO UPDATE SET local = ?2, dirty = (?2 != remote AND NOT remoteNew)");
        st.bind(1, key);
        st.bind(2, value);
        st.step();
    });
}

void Library::applyRemotePosition(const std::string& key, const std::string& value, int64_t version) {
    guarded([&] {
        // News only if the Kindle has its own place and it differs. Then the Kindle's place is not
        // sent until the reader asks (Stay sends it): it must not overwrite the newer one unseen.
        // Our own write coming back (no newer than what we sent) is not news.
        Stmt st = db_.prepare(
            "INSERT INTO reading_positions (attachmentKey, remote, remoteVersion) VALUES (?1, ?2, ?3) "
            "ON CONFLICT(attachmentKey) DO UPDATE SET remote = ?2, remoteVersion = ?3, "
            "remoteNew = (local != '' AND local != ?2 AND lastSent != ?2), "
            "dirty = CASE WHEN local != '' AND local != ?2 AND lastSent != ?2 THEN 0 ELSE dirty AND local != ?2 END "
            "WHERE remoteVersion < ?3");
        st.bind(1, key);
        st.bind(2, value);
        st.bind(3, version);
        st.step();
    });
}

void Library::markPositionSending(const std::string& key, const std::string& value) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE reading_positions SET lastSent = ?2 WHERE attachmentKey = ?1");
        st.bind(1, key);
        st.bind(2, value);
        st.step();
    });
}

void Library::holdRemotePosition(const std::string& key) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE reading_positions SET remoteNew = 1, dirty = 0 WHERE attachmentKey = ? AND remote != ''");
        st.bind(1, key);
        st.step();
    });
}

void Library::markPositionSent(const std::string& key, const std::string& value, int64_t version) {
    guarded([&] {
        Stmt st = db_.prepare(
            "UPDATE reading_positions SET remote = ?2, remoteVersion = ?3, remoteNew = 0, dirty = (local != ?2), "
            "lastSent = ?2 WHERE attachmentKey = ?1");
        st.bind(1, key);
        st.bind(2, value);
        st.bind(3, version);
        st.step();
    });
}

void Library::answerRemotePosition(const std::string& key, bool go, int64_t version) {
    guarded([&] {
        Stmt st = db_.prepare(go ? "UPDATE reading_positions SET local = remote, dirty = 0, remoteNew = 0 "
                                   "WHERE attachmentKey = ?1 AND remoteVersion = ?2"
                                 : "UPDATE reading_positions SET dirty = (local != remote), remoteNew = 0 "
                                   "WHERE attachmentKey = ?1 AND remoteVersion = ?2");
        st.bind(1, key);
        st.bind(2, version);
        st.step();
    });
}

std::vector<ReadingPosition> Library::dirtyPositions(int64_t lib) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kPositionColumns + " FROM reading_positions p WHERE dirty = 1" +
                              inLib(lib, "coalesce((SELECT lib FROM attachments WHERE key = p.attachmentKey), 0)"));
        std::vector<ReadingPosition> out;
        while (st.step()) out.push_back(readPosition(st));
        return out;
    });
}

std::vector<Bookmark> Library::bookmarks(const std::string& key) {
    std::vector<Bookmark> out;
    const auto j = json::parse(metaValue("bookmarks:" + key), nullptr, false);
    if (!j.is_array()) return out;
    for (const auto& b : j)
        if (b.is_object() && b.contains("pos") && b["pos"].is_string())
            out.push_back({b["pos"].get<std::string>(), b.value("chapter", ""), b.value("ms", int64_t{0})});
    return out;
}

namespace {
std::string bookmarksJson(const std::vector<Bookmark>& marks) {
    json j = json::array();
    for (const auto& b : marks) j.push_back({{"pos", b.position}, {"chapter", b.chapter}, {"ms", b.createdMs}});
    return j.dump();
}
}  // namespace

void Library::addBookmark(const std::string& key, const Bookmark& b) {
    auto marks = bookmarks(key);
    for (const auto& m : marks)
        if (m.position == b.position) return;
    marks.push_back(b);
    setMetaValue("bookmarks:" + key, bookmarksJson(marks));
}

void Library::removeBookmark(const std::string& key, const std::string& position) {
    auto marks = bookmarks(key);
    marks.erase(std::remove_if(marks.begin(), marks.end(), [&](const Bookmark& m) { return m.position == position; }),
                marks.end());
    setMetaValue("bookmarks:" + key, bookmarksJson(marks));
}

int64_t Library::settingsVersion() {
    const std::string v = metaValue("settings.version");
    return v.empty() ? 0 : std::stoll(v);
}

void Library::setSettingsVersion(int64_t v) { setMetaValue("settings.version", std::to_string(v)); }

void Library::removeDownload(const std::string& attachmentKey) {
    auto a = attachment(attachmentKey);
    if (!a || a->localPath.empty()) return;
    deleteDownloadedCopy(attachmentKey, a->localPath);  // <files>/<attachmentKey>/<name>, folder too
    setFileState(attachmentKey, AttachmentRecord::State::Remote, "");
}

std::vector<std::pair<std::string, int64_t>> Library::topTags(int n) {
    return guarded([&] {
        Stmt st = db_.prepare(
            "SELECT t.value, count(*) FROM items i, json_each(i.tags) t WHERE i.parentKey = ''" + notTrashed("i.key") +
            shownLib("i.") + " GROUP BY t.value ORDER BY 2 DESC, 1 LIMIT ?");
        st.bind(1, int64_t{n});
        std::vector<std::pair<std::string, int64_t>> out;
        while (st.step()) out.emplace_back(st.text(0), st.integer(1));
        return out;
    });
}

void Library::replaceLibraryTags(int64_t lib, const std::vector<std::pair<std::string, int64_t>>& tags) {
    guarded([&] {
        auto tx = begin();
        Stmt del = db_.prepare("DELETE FROM library_tags WHERE lib = ?");
        del.bind(1, lib).step();
        Stmt ins = db_.prepare("INSERT OR REPLACE INTO library_tags(lib, tag, numItems) VALUES(?1, ?2, ?3)");
        for (const auto& [tag, count] : tags) {
            if (tag.empty()) continue;
            ins.reset();
            ins.bind(1, lib).bind(2, tag).bind(3, count).step();
        }
        tx.commit();
    });
}

std::vector<std::pair<std::string, int64_t>> Library::libraryTags() {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT tag, SUM(numItems) FROM library_tags WHERE 1=1" + shownLib("") +
                              " GROUP BY tag ORDER BY 2 DESC, 1");
        std::vector<std::pair<std::string, int64_t>> out;
        while (st.step()) out.emplace_back(st.text(0), st.integer(1));
        return out;
    });
}

int64_t Library::tagsVersion(int64_t lib) {
    const std::string v = metaValue("tags_version:" + std::to_string(lib));
    try {
        return v.empty() ? 0 : std::stoll(v);
    } catch (...) {
        return 0;
    }
}

void Library::setTagsVersion(int64_t lib, int64_t version) {
    setMetaValue("tags_version:" + std::to_string(lib), std::to_string(version));
}

namespace {
void markKept(std::vector<CollectionEntry>& entries, const std::vector<std::string>& kept) {
    for (auto& e : entries) e.kept = std::find(kept.begin(), kept.end(), e.collection.key) != kept.end();
}
// In Zotero's order (collectionSortKey), not SQLite's.
void zoteroOrder(std::vector<CollectionEntry>& entries) {
    std::vector<std::pair<std::string, CollectionEntry>> keyed;
    keyed.reserve(entries.size());
    for (auto& e : entries) keyed.emplace_back(collectionSortKey(e.collection.name), std::move(e));
    std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < keyed.size(); ++i) entries[i] = std::move(keyed[i].second);
}
}  // namespace

std::vector<CollectionEntry> Library::childCollections(const std::string& parentKey, int64_t lib) {
    return guarded([&] {
        Stmt st = db_.prepare(
            "SELECT c.key, c.name, c.parentKey, c.version, "
            "(SELECT count(*) FROM item_collections ic WHERE ic.collectionKey = c.key" + notTrashed("ic.itemKey") + "), "
            "EXISTS (SELECT 1 FROM collections d WHERE d.parentKey = c.key), c.lib "
            "FROM collections c WHERE c.parentKey = ?" + shownLib("c.") +
            (lib == kAllLibraries ? std::string() : " AND c.lib = " + std::to_string(lib)) + " ORDER BY c.name COLLATE NOCASE");
        st.bind(1, parentKey);
        std::vector<CollectionEntry> out;
        while (st.step())
            out.push_back({{st.text(0), st.text(1), st.text(2), st.integer(3), st.integer(6)}, st.integer(4), st.integer(5) != 0});
        markKept(out, keptCollections());
        zoteroOrder(out);
        return out;
    });
}

std::vector<std::string> Library::pinnedCollections() {
    std::vector<std::string> out;
    const auto j = json::parse(metaValue("pinnedCollections"), nullptr, false);
    if (!j.is_array()) return out;
    for (const auto& k : j)
        if (k.is_string()) out.push_back(k.get<std::string>());
    return out;
}

void Library::setCollectionPinned(const std::string& key, bool pinned) {
    auto keys = pinnedCollections();
    const bool was = std::find(keys.begin(), keys.end(), key) != keys.end();
    if (was == pinned) return;  // already so: keeps its place
    if (pinned) keys.push_back(key);
    else keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end());
    setMetaValue("pinnedCollections", json(keys).dump());
}

std::vector<std::string> Library::keptCollections() {
    std::vector<std::string> out;
    const auto j = json::parse(metaValue("keptCollections"), nullptr, false);
    if (!j.is_array()) return out;
    for (const auto& k : j)
        if (k.is_string()) out.push_back(k.get<std::string>());
    return out;
}

void Library::setCollectionKept(const std::string& key, bool kept) {
    auto keys = keptCollections();
    const bool was = std::find(keys.begin(), keys.end(), key) != keys.end();
    if (was == kept) return;
    if (kept) keys.push_back(key);
    else keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end());
    setMetaValue("keptCollections", json(keys).dump());
}

std::vector<ItemRow> Library::collectionFiles(const std::string& collectionKey) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kRowColumns + " FROM items i" + kRowJoins +
                              " WHERE i.parentKey = ''" + notTrashed("i.key") + shownLib("i.") +
                              " AND i.readableKey != '' AND i.key IN (SELECT itemKey FROM item_collections WHERE collectionKey IN ("
                              "WITH RECURSIVE sub(key) AS (SELECT ?1 UNION SELECT c.key FROM collections c JOIN sub ON c.parentKey = sub.key) "
                              "SELECT key FROM sub)) ORDER BY i.title COLLATE NOCASE, i.key");
        st.bind(1, collectionKey);
        std::vector<ItemRow> out;
        for (auto& row : readRows(st, readTag())) {
            if (row.files <= 1) {
                out.push_back(std::move(row));
                continue;
            }
            out.push_back(row);  // the one Open opens first, then the item's other files
            for (const auto& a : readableAttachments(row.key))
                if (a.key != row.attachmentKey) {
                    ItemRow other = row;
                    other.attachmentKey = a.key;
                    other.badge = fileLabel(a.contentType);
                    other.fileState = a.state;
                    out.push_back(std::move(other));
                }
        }
        return out;
    });
}

std::vector<CollectionEntry> Library::collectionsTab() {
    const auto all = allCollections();
    auto find = [&](const std::string& key) -> const CollectionEntry* {
        for (const auto& e : all)
            if (e.collection.key == key) return &e;
        return nullptr;
    };
    std::vector<CollectionEntry> out;
    const auto pins = pinnedCollections();
    for (const auto& key : pins)
        if (const CollectionEntry* e = find(key)) {
            CollectionEntry p = *e;
            p.pinned = true;
            if (const CollectionEntry* parent = find(p.collection.parentKey)) p.parentName = parent->collection.name;
            out.push_back(std::move(p));
        }
    for (const auto& e : all)
        if (e.collection.parentKey.empty() && e.collection.lib == kMyLibrary &&
            std::find(pins.begin(), pins.end(), e.collection.key) == pins.end())
            out.push_back(e);
    return out;
}

std::vector<CollectionEntry> Library::allCollections() {
    return guarded([&] {
        Stmt st = db_.prepare(
            "SELECT c.key, c.name, c.parentKey, c.version, "
            "(SELECT count(*) FROM item_collections ic WHERE ic.collectionKey = c.key" + notTrashed("ic.itemKey") + "), "
            "EXISTS (SELECT 1 FROM collections d WHERE d.parentKey = c.key), c.lib "
            "FROM collections c WHERE 1" + shownLib("c.") + " ORDER BY c.name COLLATE NOCASE");
        std::vector<CollectionEntry> out;
        while (st.step())
            out.push_back({{st.text(0), st.text(1), st.text(2), st.integer(3), st.integer(6)}, st.integer(4), st.integer(5) != 0});
        markKept(out, keptCollections());
        zoteroOrder(out);
        return out;
    });
}

std::vector<std::string> Library::openedItemKeys(int64_t lib, int limit) {
    return guarded([&] {
        Stmt st = db_.prepare(
            "SELECT itemKey FROM reading_state WHERE openedMs > 0 AND coalesce((SELECT lib FROM items WHERE key = "
            "reading_state.itemKey), 0) IN (SELECT 0 UNION SELECT id FROM libraries WHERE enabled = 1 AND gone = 0 AND keyRead = 1) "
            "AND (?1 < 0 OR coalesce((SELECT lib FROM items WHERE key = reading_state.itemKey), 0) = ?1) "
            "ORDER BY openedMs DESC LIMIT ?2");
        st.bind(1, lib).bind(2, int64_t{limit});
        std::vector<std::string> out;
        while (st.step()) out.push_back(st.text(0));
        return out;
    });
}

ReadingInfo Library::readingInfo(const std::string& itemKey) {
    return guarded([&] {
        ReadingInfo info;
        Stmt st = db_.prepare("SELECT openedMs, progress FROM reading_state WHERE itemKey = ?");
        st.bind(1, itemKey);
        if (st.step() && st.integer(0) > 0) {
            info.openedMs = st.integer(0);
            info.progress = std::clamp(st.real(1), 0.0, 1.0);
        }
        Stmt f = db_.prepare("SELECT readableType FROM items WHERE key = ?");
        f.bind(1, itemKey);
        if (f.step()) info.format = f.text(0);
        return info;
    });
}

std::vector<ItemRow> Library::recentlyOpened(int limit) {
    std::vector<ItemRow> rows;
    for (const auto& k : openedItemKeys(kAllLibraries, limit))
        if (auto r = rowFor(k)) rows.push_back(std::move(*r));
    return rows;
}

std::vector<NoteRow> Library::recentAnnotations(int offset, int limit, const std::string& query, const std::string& tag) {
    const std::string fts = ftsQuery(query);
    if (!query.empty() && fts.empty()) return {};
    return guarded([&] {
        std::string cols;
        for (const char* c : {"key", "parentKey", "type", "text", "comment", "color", "pageLabel", "sortIndex", "position",
                              "tags", "version", "dirty", "conflict", "createdHere", "json", "dateModified", "deletedHere",
                              "localOnly", "conflictOf", "lib", "authorId", "authorName"})
            cols += std::string(cols.empty() ? "" : ", ") + "n." + c;
        Stmt st = db_.prepare("SELECT " + cols +
                              ", coalesce(i.key, ''), coalesce(i.title, '') FROM annotations n "
                              "LEFT JOIN attachments a ON a.key = n.parentKey "
                              "LEFT JOIN items i ON i.key = CASE WHEN a.parentKey = '' THEN a.key ELSE a.parentKey END "
                              // Only an item that is there: one trashed in Zotero leaves its files and
                              // their highlights behind (rows with no title that open nothing).
                              "WHERE n.deletedHere = 0 AND i.key IS NOT NULL" + notTrashed("i.key") + shownLib("n.") +
                              (tag.empty() ? std::string() : std::string(" AND EXISTS (SELECT 1 FROM json_each(n.tags) WHERE value = ?4)")) +
                              (fts.empty() ? std::string(" ORDER BY n.dateModified DESC, n.key")
                                           : std::string(" AND n.rowid IN (SELECT rowid FROM note_fts WHERE note_fts MATCH ?3) "
                                                         "ORDER BY i.title COLLATE NOCASE, i.key, n.parentKey, n.sortIndex, n.key")) +
                              " LIMIT ?1 OFFSET ?2");
        st.bind(1, int64_t{limit}).bind(2, int64_t{offset});
        if (!fts.empty()) st.bind(3, fts);
        if (!tag.empty()) st.bind(4, tag);
        std::vector<NoteRow> out;
        while (st.step()) {
            NoteRow row;
            row.annotation = readAnnotation(st);
            row.itemKey = st.text(22);
            row.itemTitle = st.text(23);
            out.push_back(std::move(row));
        }
        return out;
    });
}

int64_t Library::countAnnotations(const std::string& query, const std::string& tag) {
    const std::string fts = ftsQuery(query);
    if (!query.empty() && fts.empty()) return 0;
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT count(*) FROM annotations n WHERE deletedHere = 0") + shownLib("n.") +
                              " AND EXISTS (SELECT 1 FROM attachments a JOIN items i ON i.key = CASE WHEN a.parentKey = '' "
                              "THEN a.key ELSE a.parentKey END WHERE a.key = n.parentKey" + notTrashed("i.key") + ")" +
                              (fts.empty() ? "" : " AND rowid IN (SELECT rowid FROM note_fts WHERE note_fts MATCH ?1)") +
                              (tag.empty() ? "" : " AND EXISTS (SELECT 1 FROM json_each(n.tags) WHERE value = ?2)"));
        if (!fts.empty()) st.bind(1, fts);
        if (!tag.empty()) st.bind(2, tag);
        st.step();
        return st.integer(0);
    });
}

void Library::markOpened(const std::string& itemKey, const std::string& attachmentKey, int64_t nowMs) {
    guarded([&] {
        Stmt was = db_.prepare("SELECT attachmentKey FROM reading_state WHERE itemKey = ?");
        was.bind(1, itemKey);
        const std::string before = was.step() ? was.text(0) : std::string{};
        Stmt st = db_.prepare(
            "INSERT INTO reading_state (itemKey, attachmentKey, openedMs) VALUES (?, ?, ?) ON CONFLICT(itemKey) DO UPDATE "
            "SET attachmentKey = excluded.attachmentKey, openedMs = excluded.openedMs");
        st.bind(1, itemKey).bind(2, attachmentKey).bind(3, nowMs).step();
        // The item's place and progress are its file's: another file of it brings its own.
        Stmt place = db_.prepare(
            "UPDATE reading_state SET location = coalesce((SELECT location FROM file_reading WHERE attachmentKey = ?2), ''), "
            "progress = coalesce((SELECT progress FROM file_reading WHERE attachmentKey = ?2), 0) WHERE itemKey = ?1 "
            "AND (?3 OR EXISTS (SELECT 1 FROM file_reading WHERE attachmentKey = ?2))");
        place.bind(1, itemKey).bind(2, attachmentKey).bind(3, int64_t{!before.empty() && before != attachmentKey}).step();
    });
}

std::optional<ReadingState> Library::lastOpened() {
    return guarded([&]() -> std::optional<ReadingState> {
        // The item (not trashed) and its file still there: otherwise the next most recent.
        Stmt st = db_.prepare(
            "SELECT itemKey, attachmentKey, openedMs, progress, location FROM reading_state WHERE openedMs > 0 "
            "AND coalesce((SELECT lib FROM items WHERE key = reading_state.itemKey), 0) IN "
            "(SELECT 0 UNION SELECT id FROM libraries WHERE enabled = 1 AND gone = 0 AND keyRead = 1) "
            "AND EXISTS (SELECT 1 FROM items i WHERE i.key = reading_state.itemKey" + notTrashed("i.key") + ") "
            "AND (attachmentKey = '' OR EXISTS (SELECT 1 FROM attachments a WHERE a.key = reading_state.attachmentKey)) "
            "ORDER BY openedMs DESC LIMIT 1");
        if (!st.step()) return std::nullopt;
        return ReadingState{st.text(0), st.text(1), st.integer(2), st.real(3), st.text(4)};
    });
}

std::string Library::readTag() {
    return guarded([&] {
        const std::string t = meta("readTag");
        return t.empty() ? std::string(kDefaultReadTag) : t;
    });
}

void Library::setReadTag(const std::string& tag) {
    guarded([&] { setMeta("readTag", tag.empty() ? std::string(kDefaultReadTag) : tag); });
}

bool Library::isRead(const std::string& itemKey) {
    return guarded([&] {
        const std::string tag = readTag();
        Stmt st = db_.prepare(
            "SELECT i.tags, coalesce(m.read, -1), coalesce(m.tag, '') FROM items i "
            "LEFT JOIN read_marks m ON m.itemKey = i.key WHERE i.key = ?");
        st.bind(1, itemKey);
        if (!st.step()) return false;
        return isReadNow(strings(st.text(0)), st.integer(1) >= 0, st.integer(1) == 1, st.text(2), tag);
    });
}

void Library::markRead(const std::string& itemKey, bool read) {
    guarded([&] {
        Stmt st = db_.prepare(
            "INSERT INTO read_marks (itemKey, read, tag) VALUES (?, ?, ?) ON CONFLICT(itemKey) DO UPDATE "
            "SET read = excluded.read, tag = excluded.tag");
        st.bind(1, itemKey).bind(2, int64_t{read}).bind(3, readTag()).step();
    });
}

std::vector<ReadMark> Library::readMarks(int64_t lib) {
    return guarded([&] {
        std::vector<ReadMark> out;
        Stmt st = db_.prepare("SELECT itemKey, read, tag FROM read_marks m WHERE 1" +
                              inLib(lib, "coalesce((SELECT lib FROM items WHERE key = m.itemKey), 0)") + " ORDER BY itemKey");
        while (st.step()) out.push_back({st.text(0), st.integer(1) != 0, st.text(2)});
        return out;
    });
}

void Library::clearReadMark(const ReadMark& m) {
    guarded([&] {
        Stmt st = db_.prepare("DELETE FROM read_marks WHERE itemKey = ? AND read = ? AND tag = ?");
        st.bind(1, m.itemKey).bind(2, int64_t{m.read}).bind(3, m.tag).step();
    });
}

std::optional<ItemRecord> Library::item(const std::string& key) {
    return guarded([&]() -> std::optional<ItemRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kItemColumns + " FROM items WHERE key = ?" + notTrashed("items.key"));
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return readItem(st);
    });
}

std::optional<ItemRecord> Library::zoteroItem(const std::string& key) {
    return guarded([&]() -> std::optional<ItemRecord> {
        Stmt st = db_.prepare(std::string("SELECT ") + kItemColumns + " FROM items WHERE key = ?");
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        ItemRecord r = readItem(st);
        baseLists(r.json, r.tags, r.collections);  // without pending changes (when it holds them)
        return r;
    });
}

std::optional<ReadingState> Library::readingState(const std::string& itemKey) {
    return guarded([&]() -> std::optional<ReadingState> {
        Stmt st = db_.prepare("SELECT itemKey, attachmentKey, openedMs, progress, location FROM reading_state WHERE itemKey = ?");
        st.bind(1, itemKey);
        if (!st.step()) return std::nullopt;
        return ReadingState{st.text(0), st.text(1), st.integer(2), st.real(3), st.text(4)};
    });
}

void Library::saveReading(const std::string& itemKey, const std::string& location, double progress) {
    std::string file = guarded([&] {
        Stmt st = db_.prepare(
            "SELECT coalesce(nullif((SELECT attachmentKey FROM reading_state WHERE itemKey = ?1), ''), "
            "(SELECT readableKey FROM items WHERE key = ?1), '')");
        st.bind(1, itemKey);
        return st.step() ? st.text(0) : std::string{};
    });
    saveReading(itemKey, file, location, progress);
}

void Library::saveReading(const std::string& itemKey, const std::string& attachmentKey, const std::string& location,
                          double progress) {
    guarded([&] {
        Stmt st = db_.prepare(
            "INSERT INTO reading_state (itemKey, location, progress) VALUES (?, ?, ?) ON CONFLICT(itemKey) DO UPDATE "
            "SET location = excluded.location, progress = excluded.progress");
        st.bind(1, itemKey).bind(2, location);
        st.bindReal(3, progress);
        st.step();
        if (attachmentKey.empty()) return;
        Stmt file = db_.prepare(
            "INSERT INTO file_reading (attachmentKey, location, progress) VALUES (?, ?, ?) ON CONFLICT(attachmentKey) DO "
            "UPDATE SET location = excluded.location, progress = excluded.progress");
        file.bind(1, attachmentKey).bind(2, location);
        file.bindReal(3, progress);
        file.step();
    });
}

std::string Library::readingLocation(const std::string& attachmentKey) {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT location FROM file_reading WHERE attachmentKey = ?");
        st.bind(1, attachmentKey);
        return st.step() ? st.text(0) : std::string{};
    });
}

void Library::setFileState(const std::string& attachmentKey, AttachmentRecord::State state, const std::string& localPath) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE attachments SET state = ?, localPath = ? WHERE key = ?");
        st.bind(1, static_cast<int64_t>(state)).bind(2, localPath).bind(3, attachmentKey).step();
    });
}

std::vector<std::string> Library::filesOfManyFileItems(int64_t lib) {
    return guarded([&] {
        const std::string readable = readableFile();
        Stmt st = db_.prepare("SELECT key FROM attachments WHERE " + readable + inLib(lib) + " AND parentKey IN (SELECT parentKey FROM "
                              "attachments WHERE parentKey != '' AND " + readable + " GROUP BY parentKey HAVING count(*) > 1) ORDER BY key");
        std::vector<std::string> out;
        while (st.step()) out.push_back(st.text(0));
        return out;
    });
}

std::vector<std::string> Library::attachmentKeys() {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT key FROM attachments");
        std::vector<std::string> out;
        while (st.step()) out.push_back(st.text(0));
        return out;
    });
}

std::vector<AttachmentRecord> Library::downloadedAttachments() {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAttachmentColumns + " FROM attachments WHERE state = ? ORDER BY key");
        st.bind(1, static_cast<int64_t>(AttachmentRecord::State::Local));
        return readAttachments(st);
    });
}

std::string newLocalKey() {
    static std::mutex mu;
    static std::mt19937 rng{std::random_device{}()};
    static const char* alphabet = "23456789ABCDEFGHIJKLMNPQRSTUVWXYZ";
    std::string k(8, '2');
    std::lock_guard<std::mutex> lock(mu);
    for (auto& c : k) c = alphabet[rng() % 33];
    return k;
}

bool isZoteroKey(const std::string& k) {
    return k.size() == 8 && k.find_first_not_of("23456789ABCDEFGHIJKLMNPQRSTUVWXYZ") == std::string::npos;
}

std::string Library::createAnnotation(AnnotationRecord a) {
    do a.key = newLocalKey();
    while (annotation(a.key) || objectVersion(a.key) > 0);
    // In its file's library; in a group, made by this user.
    if (auto file = attachment(a.parentKey)) a.lib = file->lib;
    if (a.lib != kMyLibrary) {
        a.authorId = userId();
        a.authorName = userName();
    }
    a.version = 0;
    a.createdHere = true;
    a.dirty = true;
    a.conflict = a.deletedHere = false;
    a.conflictOf.clear();
    a.dateModified = nowUtc();
    upsertAnnotation(a);
    return a.key;
}

bool Library::editAnnotation(const AnnotationRecord& edited) {
    auto old = annotation(edited.key);
    if (!old || old->deletedHere) return false;
    if (!annotationEditable(*old)) {  // another member's, or a read-only group's: never changed here
        log(LogLevel::Warn, "library: %s may not be edited here; edit ignored", edited.key.c_str());
        return false;
    }
    AnnotationRecord a = edited;
    a.version = old->version;
    a.createdHere = old->createdHere;
    a.conflict = old->conflict;
    a.conflictOf = old->conflictOf;
    a.localOnly = old->localOnly;
    a.lib = old->lib;  // who made it, and where, are not the edit's to change
    a.authorId = old->authorId;
    a.authorName = old->authorName;
    a.deletedHere = false;
    a.dirty = !old->conflict;  // a conflict copy is only sent once re-applied
    a.dateModified = nowUtc();
    upsertAnnotation(a);
    return true;
}

namespace {
constexpr const char* kUploadsSent = "annotations.uploadsSent";  // keys, one per line
}  // namespace

void Library::markUploadSent(const std::vector<std::string>& keys) {
    std::string kept;
    std::istringstream in(metaValue(kUploadsSent));
    for (std::string k; std::getline(in, k);)  // only those still waiting for a version
        if (auto a = annotation(k); a && a->version == 0) kept += k + "\n";
    for (const auto& k : keys)
        if (kept.find(k + "\n") == std::string::npos) kept += k + "\n";
    setMetaValue(kUploadsSent, kept);
}

bool Library::uploadSent(const std::string& key) {
    return ("\n" + metaValue(kUploadsSent)).find("\n" + key + "\n") != std::string::npos;
}

bool Library::deleteAnnotation(const std::string& key) {
    auto a = annotation(key);
    if (!a) return false;
    if (!annotationEditable(*a)) {  // another member's, or a read-only group's: never deleted here
        log(LogLevel::Warn, "library: %s may not be deleted here; ignored", key.c_str());
        return false;
    }
    if (a->version == 0 && !uploadSent(key)) {  // never left the Kindle
        removeObject("annotation", key);
        return true;
    }
    a->deletedHere = true;
    a->dirty = true;
    upsertAnnotation(*a);
    return true;
}

std::vector<AnnotationRecord> Library::pendingDeletions(int64_t lib) {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAnnotationColumns +
                              " FROM annotations WHERE deletedHere = 1" + inLib(lib) + " ORDER BY key");
        return readAnnotations(st);
    });
}

std::vector<AnnotationRecord> Library::conflicts() {
    return guarded([&] {
        Stmt st = db_.prepare(std::string("SELECT ") + kAnnotationColumns +
                              " FROM annotations WHERE conflict = 1 ORDER BY dateModified DESC, key");
        return readAnnotations(st);
    });
}

void Library::discardConflict(const std::string& key) {
    auto a = annotation(key);
    if (a && a->conflict) removeObject("annotation", key);
}

std::string Library::reapplyConflict(const std::string& key) {
    auto copy = annotation(key);
    if (!copy || !copy->conflict) return {};
    if (awaitingZoteroCopy(key)) return {};  // its original is on Zotero, not back here yet
    if (!libraryEditable(copy->lib)) return {};  // read-only group: never delete the user's conflict copy
    auto original = copy->conflictOf.empty() ? std::nullopt : annotation(copy->conflictOf);
    if (original && !original->deletedHere && !annotationEditable(*original)) return {};
    auto tx = begin();
    removeObject("annotation", key);
    std::string result;
    if (original && !original->deletedHere) {
        AnnotationRecord a = *copy;
        a.key = original->key;
        if (!editAnnotation(a)) return {};  // tx rolls back on return without commit
        result = a.key;
    } else {
        result = createAnnotation(*copy);
    }
    tx.commit();
    return result;
}

namespace {
constexpr const char* kRefetchMeta = "refetchAnnotations";  // {annotationKey: lib}
}

void Library::queueRefetch(const std::string& annotationKey, int64_t lib) {
    auto j = json::parse(metaValue(kRefetchMeta), nullptr, false);
    if (!j.is_object()) j = json::object();
    j[annotationKey] = lib;
    setMetaValue(kRefetchMeta, j.dump());
}

std::vector<std::string> Library::refetchQueue(int64_t lib) {
    std::vector<std::string> out;
    const auto j = json::parse(metaValue(kRefetchMeta), nullptr, false);
    if (!j.is_object()) return out;
    for (const auto& [key, l] : j.items())
        if (l.is_number_integer() && l.get<int64_t>() == lib) out.push_back(key);
    return out;
}

void Library::refetchDone(const std::vector<std::string>& annotationKeys) {
    auto j = json::parse(metaValue(kRefetchMeta), nullptr, false);
    if (!j.is_object()) return;
    size_t erased = 0;
    for (const auto& k : annotationKeys) erased += j.erase(k);
    if (erased) setMetaValue(kRefetchMeta, j.dump());
}

void Library::pruneRefetch() {
    auto j = json::parse(metaValue(kRefetchMeta), nullptr, false);
    if (!j.is_object()) return;
    size_t before = j.size();
    for (auto it = j.begin(); it != j.end();)
        it = it->is_number_integer() && libraryShown(it->get<int64_t>()) ? std::next(it) : j.erase(it);
    if (j.size() != before) setMetaValue(kRefetchMeta, j.dump());
}

bool Library::awaitingZoteroCopy(const std::string& conflictKey) {
    auto copy = annotation(conflictKey);
    if (!copy || !copy->conflict || copy->conflictOf.empty() || annotation(copy->conflictOf)) return false;
    const auto j = json::parse(metaValue(kRefetchMeta), nullptr, false);
    if (!j.is_object() || !j.contains(copy->conflictOf)) return false;
    const auto& lib = j[copy->conflictOf];
    return lib.is_number_integer() && libraryShown(lib.get<int64_t>());  // else no pull will bring it
}

// ---- Libraries -----------------------------------------------------------------------------

namespace {
constexpr const char* kLibraryColumns = "id, name, enabled, gone, canEdit, canEditFiles, keyRead = 0, "
    "(SELECT count(*) FROM items i WHERE i.lib = libraries.id AND i.parentKey = ''";
LibraryInfo readLibrary(const Stmt& st) {
    LibraryInfo l;
    l.id = st.integer(0);
    l.name = st.text(1);
    l.enabled = st.integer(2) != 0;
    l.gone = st.integer(3) != 0;
    l.canEdit = st.integer(4) != 0;
    l.canEditFiles = st.integer(5) != 0;
    l.unreadable = st.integer(6) != 0;
    l.items = st.integer(7);
    return l;
}
}  // namespace

std::vector<LibraryInfo> Library::libraries(bool includeHidden) {
    return guarded([&] {
        std::vector<LibraryInfo> out;
        LibraryInfo mine;
        mine.name = "My Library";
        Stmt count = db_.prepare("SELECT count(*) FROM items i WHERE i.lib = 0 AND i.parentKey = ''" + notTrashed("i.key"));
        count.step();
        mine.items = count.integer(0);
        out.push_back(mine);
        Stmt st = db_.prepare(std::string("SELECT ") + kLibraryColumns + notTrashed("i.key") +
                              ") FROM libraries WHERE id != 0" +
                              (includeHidden ? "" : " AND enabled = 1 AND gone = 0 AND keyRead = 1") + " ORDER BY name COLLATE NOCASE, id");
        while (st.step()) out.push_back(readLibrary(st));
        return out;
    });
}

std::optional<LibraryInfo> Library::libraryInfo(int64_t lib) {
    for (auto& l : libraries(true))
        if (l.id == lib) return l;
    return std::nullopt;
}

std::string Library::libraryName(int64_t lib) {
    if (lib == kMyLibrary) return "My Library";
    return guarded([&] {
        Stmt st = db_.prepare("SELECT name FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() ? st.text(0) : std::string{};
    });
}

std::vector<int64_t> Library::syncedGroups() {
    return guarded([&] {
        std::vector<int64_t> out;
        Stmt st = db_.prepare("SELECT id FROM libraries WHERE id != 0 AND enabled = 1 AND gone = 0 AND keyRead = 1 "
                              "ORDER BY name COLLATE NOCASE, id");
        while (st.step()) out.push_back(st.integer(0));
        return out;
    });
}

bool Library::libraryShown(int64_t lib) {
    if (lib == kMyLibrary) return true;
    return guarded([&] {
        Stmt st = db_.prepare("SELECT enabled AND NOT gone AND keyRead FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() && st.integer(0) != 0;
    });
}

std::string Library::groupEditRefusal(int64_t lib) {
    if (lib == kMyLibrary || libraryEditable(lib)) return {};
    const std::optional<LibraryInfo> info = libraryInfo(lib);
    const std::string name = info && !info->name.empty() ? " \"" + info->name + "\"" : std::string();
    if (info && info->gone) return "the group library" + name + " is no longer available";
    if (info && info->unreadable) return "the group library" + name + " can't be read with this API key";
    if (info && !info->enabled) return "the group library" + name + " is switched off on this Kindle (Settings → Group libraries)";
    return "the group library" + name + " is read-only (the API key or the group's settings don't allow edits)";
}

int Library::refuseUnsendablePluginChanges() {
    int n = 0;
    for (const LibraryInfo& l : libraries(true)) {
        if (l.id == kMyLibrary) continue;
        std::string why = groupEditRefusal(l.id);
        if (why.empty()) continue;
        why[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(why[0])));
        for (const auto& c : pendingPluginChanges("", l.id))
            if (auto now = pluginChange(c.id); now && now->state == PluginChange::State::Pending) {
                markPluginChange(c.id, PluginChange::State::Refused, why + ".");
                ++n;
            }
    }
    return n;
}

void Library::setLibraryEnabled(int64_t lib, bool enabled) {
    if (lib == kMyLibrary) return;
    guarded([&] {
        Stmt st = db_.prepare("UPDATE libraries SET enabled = ? WHERE id = ?");
        st.bind(1, int64_t{enabled}).bind(2, lib).step();
    });
}

bool Library::libraryEditable(int64_t lib) {
    if (lib == kMyLibrary) return true;
    return guarded([&] {
        Stmt st = db_.prepare("SELECT canEdit AND enabled AND NOT gone FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() && st.integer(0) != 0;
    });
}

bool Library::libraryFilesEditable(int64_t lib) {
    if (lib == kMyLibrary) return true;
    return guarded([&] {
        Stmt st = db_.prepare("SELECT canEditFiles AND enabled AND NOT gone FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() && st.integer(0) != 0;
    });
}

std::optional<int64_t> Library::libraryOf(const std::string& key) {
    return guarded([&]() -> std::optional<int64_t> {
        Stmt st = db_.prepare(
            "SELECT lib FROM items WHERE key = ?1 UNION ALL SELECT lib FROM attachments WHERE key = ?1 "
            "UNION ALL SELECT lib FROM annotations WHERE key = ?1 UNION ALL SELECT lib FROM notes WHERE key = ?1 "
            "UNION ALL SELECT lib FROM collections WHERE key = ?1 "
            "UNION ALL SELECT lib FROM scribble_docs WHERE attachmentKey = ?1 "
            "UNION ALL SELECT lib FROM attachment_trashes WHERE key = ?1 LIMIT 1");
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return st.integer(0);
    });
}

bool Library::annotationEditable(const AnnotationRecord& a) {
    if (a.lib == kMyLibrary) return true;
    return libraryEditable(a.lib) && ownAnnotation(a);
}

bool Library::ownAnnotation(const AnnotationRecord& a) {
    if (a.lib == kMyLibrary || a.createdHere || a.authorId == 0) return true;  // made here, or nobody's on record
    const int64_t me = userId();
    return me != 0 && a.authorId == me;
}

bool Library::annotationEditable(const std::string& key) {
    auto a = annotation(key);
    return a && annotationEditable(*a);
}

int64_t Library::userId() {
    const std::string v = metaValue("zotero.userId");
    try {
        return v.empty() ? 0 : std::stoll(v);
    } catch (...) {
        return 0;
    }
}

std::string Library::userName() { return metaValue("zotero.userName"); }

void Library::setUser(int64_t id, const std::string& name) {
    guarded([&] {
        if (meta("zotero.userId") != std::to_string(id)) setMeta("zotero.userId", std::to_string(id));
        if (!name.empty() && meta("zotero.userName") != name) setMeta("zotero.userName", name);
    });
}

GroupAccess Library::keyGroupAccess() {
    const std::string v = metaValue("zotero.groupAccess");
    return v == "none" ? GroupAccess::None : v == "some" ? GroupAccess::Some : v == "all" ? GroupAccess::All : GroupAccess::Unknown;
}

void Library::setKeyGroupAccess(GroupAccess a) {
    setMetaValue("zotero.groupAccess", a == GroupAccess::None   ? "none"
                                       : a == GroupAccess::Some ? "some"
                                       : a == GroupAccess::All  ? "all"
                                                                : "");
}

namespace {
// canEdit: the key writes, and the group lets the user edit ("members": anyone; "admins": the owner
// and admins). Files likewise by fileEditing ("none": nobody).
constexpr const char* kRecomputeEditing =
    "UPDATE libraries SET canEdit = (keyRead AND keyWrite AND (libraryEditing = 'members' OR "
    "(libraryEditing = 'admins' AND admin))), canEditFiles = (keyRead AND keyWrite AND (fileEditing = 'members' OR "
    "(fileEditing = 'admins' AND admin))) WHERE id = ?";
}  // namespace

void Library::upsertGroup(const GroupMeta& g) {
    if (g.id <= 0) return;
    guarded([&] {
        atomically([&] {
            Stmt st = db_.prepare(
                "INSERT INTO libraries (id, name, groupVersion, owner, admin, libraryEditing, fileEditing) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) ON CONFLICT(id) DO UPDATE SET name = ?2, groupVersion = ?3, "
                "owner = ?4, admin = ?5, libraryEditing = ?6, fileEditing = ?7, gone = 0");
            st.bind(1, g.id).bind(2, g.name).bind(3, g.version).bind(4, g.owner).bind(5, int64_t{g.admin});
            st.bind(6, g.libraryEditing).bind(7, g.fileEditing).step();
            Stmt re = db_.prepare(kRecomputeEditing);
            re.bind(1, g.id).step();
        });
    });
}

int64_t Library::groupMetaVersion(int64_t lib) {
    return guarded([&] { return groupColumn(lib, "groupVersion"); });
}

void Library::setGroupAccess(int64_t lib, bool read, bool write) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE libraries SET keyRead = ?, keyWrite = ? WHERE id = ?");
        st.bind(1, int64_t{read}).bind(2, int64_t{write}).bind(3, lib).step();
        Stmt re = db_.prepare(kRecomputeEditing);
        re.bind(1, lib).step();
    });
}

void Library::setGroupGone(int64_t lib, bool gone) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE libraries SET gone = ? WHERE id = ?");
        st.bind(1, int64_t{gone}).bind(2, lib).step();
    });
}

void Library::markGroupUnreadable(int64_t lib, int64_t version, const std::string& name) {
    if (lib <= 0) return;
    guarded([&] {
        atomically([&] {
            Stmt st = db_.prepare(
                "INSERT INTO libraries (id, name, groupVersion, keyRead, keyWrite) VALUES (?1, ?2, ?3, 0, 0) "
                "ON CONFLICT(id) DO UPDATE SET groupVersion = ?3, keyRead = 0, keyWrite = 0, gone = 0, "
                "name = CASE WHEN ?2 != '' THEN ?2 ELSE name END");
            st.bind(1, lib).bind(2, name).bind(3, version).step();
            Stmt re = db_.prepare(kRecomputeEditing);
            re.bind(1, lib).step();
        });
    });
}

bool Library::groupMetaKnown(int64_t lib) {
    return guarded([&] {
        Stmt st = db_.prepare("SELECT libraryEditing != '' FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() && st.integer(0) != 0;
    });
}

std::string Library::groupSyncError(int64_t lib) { return metaValue("groupSyncError:" + std::to_string(lib)); }

void Library::setGroupSyncError(int64_t lib, const std::string& message) {
    if (groupSyncError(lib) != message) setMetaValue("groupSyncError:" + std::to_string(lib), message);
}

std::map<std::string, int64_t> Library::clashVersions(int64_t lib) {
    std::map<std::string, int64_t> out;
    const json j = json::parse(metaValue("clashes:" + std::to_string(lib)), nullptr, false);
    if (j.is_object())
        for (const auto& [k, v] : j.items())
            if (v.is_number_integer()) out[k] = v.get<int64_t>();
    return out;
}

void Library::setClashVersion(int64_t lib, const std::string& key, int64_t version) {
    json j = json::parse(metaValue("clashes:" + std::to_string(lib)), nullptr, false);
    if (!j.is_object()) j = json::object();
    if (j.value(key, int64_t{-1}) == version) return;
    j[key] = version;
    setMetaValue("clashes:" + std::to_string(lib), j.dump());
}

int Library::unsentIn(int64_t lib) {
    // What a sync would send of the library's: as SyncEngine::pendingChanges counts it, with a
    // switched-off group's too (Sync first switches it on for that sync). Another member's
    // annotations, and plugin changes refused at the next sync, never go.
    int n = 0;
    for (const auto& a : dirtyAnnotations(lib)) n += !a.conflict && !a.localOnly && ownAnnotation(a);
    for (const auto& a : pendingDeletions(lib)) n += ownAnnotation(a);
    n += static_cast<int>(pendingPluginChanges("", lib).size() + readMarks(lib).size() + dirtyScribbles(lib).size() +
                          pendingAttachmentTrashes(lib).size());
    return n;
}

LibraryRemoval Library::libraryRemovalCheck(int64_t lib) {
    LibraryRemoval r;
    // Can a sync still send this group's changes? It may edit (canEdit needs the key's read and
    // write) and is still there; switched off or not (Sync first switches it on).
    const bool sendable = lib == kMyLibrary || guarded([&] {
        Stmt st = db_.prepare("SELECT canEdit AND keyRead AND NOT gone FROM libraries WHERE id = ?");
        st.bind(1, lib);
        return st.step() && st.integer(0) != 0;
    });
    // Reading positions are the user's settings: My Library's pass sends them whatever the group.
    const int positions = static_cast<int>(dirtyPositions(lib).size());
    if (sendable) {
        r.unsent = unsentIn(lib) + positions;
    } else {
        // A read-only group's read marks are only ever local (nothing lost); a gone group's were
        // meant for Zotero. Its pending plugin changes are refused at the next sync.
        r.unsent = positions;
        for (const auto& a : dirtyAnnotations(lib)) r.stranded += !a.conflict && !a.localOnly;
        r.stranded += static_cast<int>(pendingDeletions(lib).size() + pendingPluginChanges("", lib).size() +
                                       dirtyScribbles(lib).size() + pendingAttachmentTrashes(lib).size());
        if (guarded([&] { return groupColumn(lib, "gone") != 0; })) r.stranded += static_cast<int>(readMarks(lib).size());
    }
    guarded([&] {
        Stmt c = db_.prepare("SELECT count(*) FROM annotations WHERE conflict = 1 AND lib = ?");
        c.bind(1, lib);
        c.step();
        r.conflicts = static_cast<int>(c.integer(0));
        Stmt d = db_.prepare("SELECT count(*) FROM attachments WHERE state = ? AND lib = ?");
        d.bind(1, static_cast<int64_t>(AttachmentRecord::State::Local)).bind(2, lib);
        d.step();
        r.downloaded = static_cast<int>(d.integer(0));
    });
    return r;
}

LibraryRemoval Library::removeLibraryData(int64_t lib, bool evenUnsent) {
    LibraryRemoval r = libraryRemovalCheck(lib);
    if (lib == kMyLibrary || lib <= 0) return r;
    if (!evenUnsent && (r.unsent > 0 || r.stranded > 0 || r.conflicts > 0)) return r;
    guarded([&] {
        atomically([&] {
            auto keysOf = [&](const char* table) {
                std::vector<std::string> out;
                Stmt st = db_.prepare(std::string("SELECT key FROM ") + table + " WHERE lib = ?");
                st.bind(1, lib);
                while (st.step()) out.push_back(st.text(0));
                return out;
            };
            const auto items = keysOf("items"), attachments = keysOf("attachments"), annotations = keysOf("annotations"),
                       notes = keysOf("notes"), collections = keysOf("collections");
            // Pending plugin changes going there end (refused), putting the local copy back first.
            for (const auto& c : pendingPluginChanges("", lib))
                if (auto now = pluginChange(c.id); now && now->state == PluginChange::State::Pending)
                    withdrawPluginChange(*now, PluginChange::State::Refused, "Its group library was removed from the Kindle.");
            // Downloaded files, then the rows.
            {
                Stmt st = db_.prepare("SELECT key, localPath FROM attachments WHERE lib = ? AND localPath != ''");
                st.bind(1, lib);
                std::vector<std::pair<std::string, std::string>> copies;
                while (st.step()) copies.emplace_back(st.text(0), st.text(1));
                for (const auto& [k, path] : copies) deleteDownloadedCopy(k, path);
            }
            auto forKeys = [&](const std::vector<std::string>& keys, const char* sql) {
                Stmt st = db_.prepare(sql);
                for (const auto& k : keys) {
                    st.bind(1, k).step();
                    st.reset();
                }
            };
            forKeys(items, "DELETE FROM item_fts WHERE rowid = (SELECT rowid FROM items WHERE key = ?)");
            forKeys(items, "DELETE FROM item_collections WHERE itemKey = ?");
            forKeys(items, "DELETE FROM reading_state WHERE itemKey = ?");
            forKeys(items, "DELETE FROM read_marks WHERE itemKey = ?");
            forKeys(attachments, "DELETE FROM file_reading WHERE attachmentKey = ?");
            forKeys(attachments, "DELETE FROM reading_positions WHERE attachmentKey = ?");
            forKeys(attachments, "DELETE FROM tracked_attachments WHERE key = ?");
            forKeys(attachments, "DELETE FROM meta WHERE key = 'bookmarks:' || ?");
            forKeys(collections, "DELETE FROM item_collections WHERE collectionKey = ?");
            for (const auto* keys : {&items, &attachments, &annotations, &notes, &collections})
                forKeys(*keys, "DELETE FROM object_versions WHERE key = ?");
            for (const char* table : {"items", "attachments", "annotations", "notes", "collections",
                                      "scribble_docs", "attachment_trashes", "library_tags"}) {
                Stmt st = db_.prepare(std::string("DELETE FROM ") + table + " WHERE lib = ?");
                st.bind(1, lib).step();
            }
            for (const char* listKey : {"pinnedCollections", "keptCollections"}) {
                std::vector<std::string> keep;
                for (const auto& k : strings(meta(listKey)))
                    if (std::find(collections.begin(), collections.end(), k) == collections.end()) keep.push_back(k);
                if (!meta(listKey).empty()) setMeta(listKey, json(keep).dump());
            }
            // Gone: forgotten. Off: kept, off, to download afresh if switched on again.
            Stmt gone = db_.prepare("DELETE FROM libraries WHERE id = ? AND gone = 1");
            gone.bind(1, lib).step();
            Stmt reset = db_.prepare(
                "UPDATE libraries SET libraryVersion = 0, settingsVersion = 0, annotationsVersion = 0, "
                "notesBackfill = 0, attachmentTitlesBackfill = 0 WHERE id = ?");
            reset.bind(1, lib).step();
            for (const auto& k : items) pending_.erase(k);
            for (const char* prefix : {"groupSyncError:", "clashes:"}) {
                Stmt m = db_.prepare("DELETE FROM meta WHERE key = ?");
                m.bind(1, prefix + std::to_string(lib)).step();
            }
        });
    });
    r.removed = true;
    return r;
}

// ---- Plugin changes ------------------------------------------------------------------------

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string str(const json& o, const char* k) {
    auto it = o.find(k);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::string yearOfDate(const std::string& date) {
    for (size_t i = 0; i + 4 <= date.size(); ++i) {
        bool digits = true;
        for (size_t j = i; j < i + 4 && digits; ++j) digits = std::isdigit(static_cast<unsigned char>(date[j])) != 0;
        const bool alone = (i == 0 || !std::isdigit(static_cast<unsigned char>(date[i - 1]))) &&
                           (i + 4 == date.size() || !std::isdigit(static_cast<unsigned char>(date[i + 4])));
        if (digits && alone) return date.substr(i, 4);
    }
    return "";
}

bool among(const std::string& s, std::initializer_list<const char*> set) {
    for (const char* x : set)
        if (s == x) return true;
    return false;
}

// zk.zotero.createItem's ItemFields (zk.d.ts) as Zotero item data, with its collections and tags.
// A field Zotero has no place for in that item type goes into `extra`, as Zotero itself writes
// such fields ("DOI: …", "arXiv: …"). nullopt if the type or title is missing.
std::optional<json> zoteroDataOf(const json& fields, const std::vector<std::string>& collections,
                                 const std::vector<std::string>& tags) {
    if (!fields.is_object()) return std::nullopt;
    const std::string type = str(fields, "type"), title = str(fields, "title");
    if (type.empty() || title.empty()) return std::nullopt;
    json d = json::object();
    d["itemType"] = type;
    d["title"] = title;
    json creators = json::array();
    if (auto it = fields.find("creators"); it != fields.end() && it->is_array())
        for (const auto& c : *it) {
            if (!c.is_object()) continue;
            json z = {{"creatorType", str(c, "type").empty() ? std::string("author") : str(c, "type")}};
            if (str(c, "first").empty() && str(c, "last").empty()) {
                z["name"] = str(c, "name");
            } else {
                z["firstName"] = str(c, "first");
                z["lastName"] = str(c, "last");
            }
            creators.push_back(std::move(z));
        }
    d["creators"] = std::move(creators);
    std::string extra = str(fields, "extra");
    auto extraLine = [&](const std::string& line) { extra += (extra.empty() ? "" : "\n") + line; };
    if (const std::string v = str(fields, "date"); !v.empty()) d["date"] = v;
    if (const std::string v = str(fields, "url"); !v.empty()) d["url"] = v;
    if (const std::string v = str(fields, "abstract"); !v.empty()) d["abstractNote"] = v;
    if (const std::string v = str(fields, "publication"); !v.empty()) {
        static const std::map<std::string, const char*> field = {
            {"journalArticle", "publicationTitle"}, {"magazineArticle", "publicationTitle"},
            {"newspaperArticle", "publicationTitle"}, {"bookSection", "bookTitle"},
            {"conferencePaper", "proceedingsTitle"}, {"webpage", "websiteTitle"}, {"blogPost", "blogTitle"},
            {"preprint", "repository"}, {"encyclopediaArticle", "encyclopediaTitle"},
            {"dictionaryEntry", "dictionaryTitle"}};
        if (auto it = field.find(type); it != field.end()) d[it->second] = v;
        else extraLine("Publication: " + v);
    }
    if (const std::string v = str(fields, "doi"); !v.empty()) {
        if (among(type, {"journalArticle", "conferencePaper", "preprint", "dataset", "standard"})) d["DOI"] = v;
        else extraLine("DOI: " + v);
    }
    if (const std::string v = str(fields, "isbn"); !v.empty()) {
        if (among(type, {"book", "bookSection", "conferencePaper", "encyclopediaArticle", "dictionaryEntry"})) d["ISBN"] = v;
        else extraLine("ISBN: " + v);
    }
    if (const std::string v = str(fields, "arxiv"); !v.empty()) {
        if (type == "preprint") d["archiveID"] = "arXiv:" + v;
        else extraLine("arXiv: " + v);
    }
    if (!extra.empty()) d["extra"] = extra;
    d["collections"] = collections;
    d["tags"] = json::array();
    for (const auto& t : tags) d["tags"].push_back({{"tag", t}});
    return d;
}

std::vector<std::string> uniqueStrings(const json& o, const char* key) {
    std::vector<std::string> out;
    if (auto it = o.find(key); it != o.end() && it->is_array())
        for (const auto& v : *it)
            if (v.is_string() && !v.get<std::string>().empty() &&
                std::find(out.begin(), out.end(), v.get<std::string>()) == out.end())
                out.push_back(v.get<std::string>());
    return out;
}

bool isListChange(PluginChange::Kind k) {
    using K = PluginChange::Kind;
    return k == K::AddTag || k == K::RemoveTag || k == K::AddToCollection || k == K::RemoveFromCollection;
}

// One tag or collection change made to lists of tags and collections.
void applyListChange(PluginChange::Kind k, const std::string& value, std::vector<std::string>& tags,
                     std::vector<std::string>& collections) {
    using K = PluginChange::Kind;
    auto& list = k == K::AddTag || k == K::RemoveTag ? tags : collections;
    const bool add = k == K::AddTag || k == K::AddToCollection;
    const bool there = std::find(list.begin(), list.end(), value) != list.end();
    if (add && !there) list.push_back(value);
    if (!add) list.erase(std::remove(list.begin(), list.end(), value), list.end());
}

}  // namespace

template <class F> void Library::atomically(F&& f) {
    if (inTx_) return f();
    auto tx = begin();
    f();
    tx.commit();
}

std::string Library::freshKey() {
    for (;;) {
        const std::string k = newLocalKey();
        Stmt st = db_.prepare(
            "SELECT EXISTS (SELECT 1 FROM items WHERE key = ?1) OR EXISTS (SELECT 1 FROM notes WHERE key = ?1) "
            "OR EXISTS (SELECT 1 FROM attachments WHERE key = ?1) OR EXISTS (SELECT 1 FROM annotations WHERE key = ?1) "
            "OR EXISTS (SELECT 1 FROM object_versions WHERE key = ?1)");
        st.bind(1, k);
        st.step();
        if (st.integer(0) == 0) return k;
    }
}

// The item's tags and collections as shown: Zotero's (in its json) with its pending changes made.
void Library::overlayPluginChanges(const std::string& itemKey) {
    Stmt row = db_.prepare("SELECT json, tags, collections FROM items WHERE key = ?");
    row.bind(1, itemKey);
    if (!row.step()) return;
    std::vector<std::string> tags, collections;
    if (!baseLists(row.text(0), tags, collections)) {
        tags = strings(row.text(1));
        collections = strings(row.text(2));
    }
    Stmt changes = db_.prepare("SELECT kind, value FROM plugin_changes WHERE itemKey = ? AND state = 'pending' ORDER BY seq");
    changes.bind(1, itemKey);
    while (changes.step()) {
        PluginChange::Kind k;
        if (kindFromName(changes.text(0), k) && isListChange(k)) applyListChange(k, changes.text(1), tags, collections);
    }
    Stmt set = db_.prepare("UPDATE items SET tags = ?, tagsText = ?, collections = ? WHERE key = ?");
    set.bind(1, json(tags).dump()).bind(2, joined(tags)).bind(3, json(collections).dump()).bind(4, itemKey).step();
    Stmt clear = db_.prepare("DELETE FROM item_collections WHERE itemKey = ?");
    clear.bind(1, itemKey).step();
    for (const auto& c : collections) {
        Stmt add = db_.prepare("INSERT OR IGNORE INTO item_collections (itemKey, collectionKey) VALUES (?, ?)");
        add.bind(1, itemKey).bind(2, c).step();
    }
    touch(itemKey);
}

std::string Library::queuePluginChange(PluginChange c, std::string* why) {
    using K = PluginChange::Kind;
    return guarded([&] {
        std::string id;
        auto refuse = [&](const std::string& reason) {
            if (why) *why = reason;
        };
        atomically([&] {
            auto trashPending = [&](const std::string& key) {
                Stmt st = db_.prepare("SELECT 1 FROM plugin_changes WHERE itemKey = ? AND kind = 'trash' AND state = 'pending'");
                st.bind(1, key);
                return st.step();
            };
            const bool pending = c.state == PluginChange::State::Pending;
            std::optional<ItemRecord> created;
            int64_t targetLib = kMyLibrary;  // the library the change goes to
            auto libOf = [&](const char* table, const std::string& key) -> std::optional<int64_t> {
                Stmt st = db_.prepare(std::string("SELECT lib FROM ") + table + " WHERE key = ?");
                st.bind(1, key);
                if (!st.step()) return std::nullopt;
                return st.integer(0);
            };
            if (pending) {
                c.dependsOn.clear();
                const std::string target = c.kind == K::AddNote ? c.parentKey : c.itemKey;
                if (c.kind != K::CreateItem && c.kind != K::DeleteNote && trashPending(target))
                    return refuse("item " + target + " is being moved to the trash");
                switch (c.kind) {
                    case K::CreateItem: {
                        json v = json::parse(c.value, nullptr, false);
                        if (!v.is_object()) return refuse("the item's fields are not JSON");
                        const auto collections = uniqueStrings(v, "collections"), tags = uniqueStrings(v, "tags");
                        for (size_t i = 0; i < collections.size(); ++i) {
                            auto in = libOf("collections", collections[i]);
                            if (!in) return refuse("no collection " + collections[i]);
                            if (i == 0) targetLib = *in;  // a new item goes to its collections' library
                            else if (*in != targetLib)
                                return refuse("the collections are in different libraries; an item can only go to one");
                        }
                        auto data = zoteroDataOf(v.contains("fields") ? v["fields"] : json(), collections, tags);
                        if (!data) return refuse("an item needs a type and a title");
                        const json& f = v["fields"];
                        ItemRecord r;
                        r.key = c.itemKey = freshKey();
                        r.itemType = str(f, "type");
                        r.title = str(f, "title");
                        r.date = str(f, "date");
                        r.year = yearOfDate(r.date);
                        r.publication = str(f, "publication");
                        for (const auto& z : (*data)["creators"])
                            r.creators.push_back({str(z, "firstName"), str(z, "lastName"), str(z, "name"), str(z, "creatorType")});
                        r.collections = collections;
                        r.tags = tags;
                        r.dateAdded = r.dateModified = nowUtc();
                        r.json = data->dump();
                        r.lib = targetLib;
                        created = std::move(r);
                        break;
                    }
                    case K::AddNote: {
                        Stmt st = db_.prepare("SELECT parentKey, itemType FROM items WHERE key = ?");
                        st.bind(1, c.parentKey);
                        if (!st.step()) return refuse("no item " + c.parentKey);
                        if (!st.text(0).empty() || st.text(1) == "attachment" || st.text(1) == "note")
                            return refuse("a note can only go on a regular item, not " + c.parentKey);
                        targetLib = *libOf("items", c.parentKey);
                        c.itemKey = freshKey();
                        break;
                    }
                    case K::DeleteNote: {
                        auto in = libOf("notes", c.itemKey);
                        if (!in) return refuse("no note " + c.itemKey);
                        targetLib = *in;
                        break;
                    }
                    case K::Trash: {
                        auto in = libOf("items", c.itemKey);
                        if (!in) return refuse("no item " + c.itemKey);
                        targetLib = *in;
                        break;
                    }
                    default: {  // a tag or collection
                        if (c.value.empty())
                            return refuse(c.kind == K::AddTag || c.kind == K::RemoveTag ? "an empty tag" : "no collection given");
                        auto in = libOf("items", c.itemKey);
                        if (!in) return refuse("no item " + c.itemKey);
                        targetLib = *in;
                        if (c.kind == K::AddToCollection) {
                            auto coll = libOf("collections", c.value);
                            if (!coll) return refuse("no collection " + c.value);
                            if (*coll != targetLib)
                                return refuse("collection " + c.value + " is in another library than item " + c.itemKey);
                        }
                        break;
                    }
                }
                // Why, in the plugin author's terms: switched off here, gone, unreadable, or read-only.
                if (std::string why = groupEditRefusal(targetLib); !why.empty()) return refuse(why);
                // Targets what a pending change creates: sent after it, withdrawn with it.
                Stmt dep = db_.prepare(
                    "SELECT id FROM plugin_changes WHERE itemKey = ? AND state = 'pending' "
                    "AND kind IN ('createItem', 'addNote') ORDER BY seq DESC LIMIT 1");
                dep.bind(1, c.kind == K::AddNote ? c.parentKey : c.itemKey);
                if (c.kind != K::CreateItem && dep.step()) c.dependsOn = dep.text(0);
            }
            do c.id = newLocalKey() + newLocalKey().substr(0, 4);
            while (pluginChange(c.id));
            if (c.createdMs == 0) c.createdMs = nowMs();
            Stmt ins = db_.prepare(
                "INSERT INTO plugin_changes (id, seq, pluginId, kind, itemKey, value, parentKey, dependsOn, state, message, "
                "createdMs, sentMs) VALUES (?1, (SELECT coalesce(max(seq), 0) + 1 FROM plugin_changes), ?2, ?3, ?4, ?5, ?6, "
                "?7, ?8, ?9, ?10, ?11)");
            ins.bind(1, c.id).bind(2, c.pluginId).bind(3, std::string(kindName(c.kind))).bind(4, c.itemKey);
            ins.bind(5, c.value).bind(6, c.parentKey).bind(7, c.dependsOn).bind(8, std::string(stateName(c.state)));
            ins.bind(9, c.message).bind(10, c.createdMs).bind(11, c.sentMs).step();
            if (pending) {
                switch (c.kind) {
                    case K::CreateItem: upsertItem(*created); break;
                    case K::AddNote: {
                        NoteRecord n;
                        n.key = c.itemKey;
                        n.parentKey = c.parentKey;
                        n.html = c.value;
                        n.json = json{{"itemType", "note"}, {"parentItem", c.parentKey}, {"note", c.value}}.dump();
                        n.dateModified = nowUtc();
                        n.createdBy = c.pluginId;
                        n.lib = targetLib;
                        upsertNote(n);
                        break;
                    }
                    case K::Trash:
                    case K::DeleteNote: break;  // hidden while pending (read-time)
                    default: {
                        // Zotero's lists kept in its json first, so the change can be taken back.
                        Stmt row = db_.prepare("SELECT json, tags, collections FROM items WHERE key = ?");
                        row.bind(1, c.itemKey);
                        if (row.step()) {
                            const std::string seeded = withBaseLists(row.text(0), strings(row.text(1)), strings(row.text(2)));
                            Stmt set = db_.prepare("UPDATE items SET json = ? WHERE key = ?");
                            set.bind(1, seeded).bind(2, c.itemKey).step();
                        }
                        overlayPluginChanges(c.itemKey);
                    }
                }
            }
            prunePluginLog(c.pluginId);
            id = c.id;
        });
        return id;
    });
}

std::optional<PluginChange> Library::pluginChange(const std::string& id) {
    return guarded([&]() -> std::optional<PluginChange> {
        Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns + " FROM plugin_changes WHERE id = ?");
        st.bind(1, id);
        if (!st.step()) return std::nullopt;
        return readChange(st);
    });
}

// Ends a pending change (and first what depends on it) and puts the local copy back.
void Library::withdrawPluginChange(const PluginChange& c, PluginChange::State state, const std::string& message,
                                   const std::string& dependentsMessage) {
    using K = PluginChange::Kind;
    std::vector<PluginChange> dependents;
    {
        Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns +
                              " FROM plugin_changes WHERE dependsOn = ? AND state = 'pending' ORDER BY seq DESC");
        st.bind(1, c.id);
        while (st.step()) dependents.push_back(readChange(st));
    }
    const bool refused = state == PluginChange::State::Refused;
    for (const auto& d : dependents)
        withdrawPluginChange(d, refused ? PluginChange::State::Refused : PluginChange::State::Cancelled,
                             !dependentsMessage.empty() ? dependentsMessage
                             : refused                  ? "Refused with what it was for."
                                                        : "Withdrawn with what it was for.",
                             dependentsMessage);
    Stmt set = db_.prepare("UPDATE plugin_changes SET state = ?, message = ? WHERE id = ?");
    set.bind(1, std::string(stateName(state))).bind(2, message).bind(3, c.id).step();
    switch (c.kind) {
        case K::CreateItem: removeObject("item", c.itemKey); break;
        case K::AddNote: removeObject("note", c.itemKey); break;
        case K::Trash:
        case K::DeleteNote: break;  // shown again: no longer pending
        default: overlayPluginChanges(c.itemKey);
    }
}

void Library::prunePluginLog(const std::string& pluginId) {
    Stmt st = db_.prepare(
        "DELETE FROM plugin_changes WHERE pluginId = ?1 AND state != 'pending' AND seq NOT IN (SELECT seq FROM "
        "plugin_changes WHERE pluginId = ?1 AND state != 'pending' ORDER BY seq DESC LIMIT ?2)");
    st.bind(1, pluginId).bind(2, int64_t{kPluginChangeLog}).step();
}

bool Library::cancelPluginChange(const std::string& pluginId, const std::string& changeId) {
    return guarded([&] {
        bool done = false;
        atomically([&] {
            auto c = pluginChange(changeId);
            if (!c || c->pluginId != pluginId || c->state != PluginChange::State::Pending) return;
            withdrawPluginChange(*c, PluginChange::State::Cancelled, "");
            prunePluginLog(pluginId);
            done = true;
        });
        return done;
    });
}

std::vector<PluginChange> Library::pendingPluginChanges(const std::string& pluginId, int64_t lib) {
    return guarded([&] {
        std::vector<PluginChange> all;
        Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns + " FROM plugin_changes WHERE state = 'pending'" +
                              (pluginId.empty() ? "" : " AND pluginId = ?") + " ORDER BY seq");
        if (!pluginId.empty()) st.bind(1, pluginId);
        while (st.step()) {
            PluginChange c = readChange(st);
            if (lib == kAllLibraries || c.lib == lib) all.push_back(std::move(c));
        }
        // Creation order already puts a change after what it depends on (that existed first);
        // kept so explicitly, should a dependency ever be queued later.
        std::vector<PluginChange> out;
        std::set<std::string> placed, visiting;
        std::map<std::string, size_t> at;
        for (size_t i = 0; i < all.size(); ++i) at[all[i].id] = i;
        std::function<void(size_t)> place = [&](size_t i) {
            const PluginChange& c = all[i];
            if (placed.count(c.id) || !visiting.insert(c.id).second) return;
            if (auto d = at.find(c.dependsOn); !c.dependsOn.empty() && d != at.end()) place(d->second);
            placed.insert(c.id);
            out.push_back(c);
        };
        for (size_t i = 0; i < all.size(); ++i) place(i);
        return out;
    });
}

std::vector<PluginChange> Library::pluginChangeLog(const std::string& pluginId, int limit) {
    return guarded([&] {
        std::vector<PluginChange> out;
        Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns +
                              " FROM plugin_changes WHERE pluginId = ? ORDER BY seq DESC LIMIT ?");
        st.bind(1, pluginId).bind(2, int64_t{limit});
        while (st.step()) out.push_back(readChange(st));
        return out;
    });
}

void Library::markPluginChange(const std::string& id, PluginChange::State state, const std::string& message,
                               int64_t sentMs) {
    using K = PluginChange::Kind;
    using S = PluginChange::State;
    guarded([&] {
        atomically([&] {
            auto c = pluginChange(id);
            if (!c || c->state != S::Pending) return;
            switch (state) {
                case S::Pending: {
                    Stmt st = db_.prepare("UPDATE plugin_changes SET message = ? WHERE id = ?");
                    st.bind(1, message).bind(2, id).step();
                    return;
                }
                case S::Sent: {
                    Stmt st = db_.prepare("UPDATE plugin_changes SET state = 'sent', message = ?, sentMs = ? WHERE id = ?");
                    st.bind(1, message).bind(2, sentMs).bind(3, id).step();
                    if (isListChange(c->kind)) {
                        // Zotero has it now: part of its copy here (until its own copy comes in).
                        Stmt row = db_.prepare("SELECT json, tags, collections FROM items WHERE key = ?");
                        row.bind(1, c->itemKey);
                        if (row.step()) {
                            json d = json::parse(withBaseLists(row.text(0), strings(row.text(1)), strings(row.text(2))));
                            std::vector<std::string> tags, collections;
                            baseLists(d.dump(), tags, collections);
                            applyListChange(c->kind, c->value, tags, collections);
                            json zt = json::array();
                            for (const auto& t : tags) {  // keeps each tag's other fields (type)
                                json entry = {{"tag", t}};
                                for (const auto& old : d["tags"])
                                    if (old.is_object() && old.value("tag", "") == t) entry = old;
                                zt.push_back(entry);
                            }
                            d["tags"] = zt;
                            d["collections"] = collections;
                            Stmt set = db_.prepare("UPDATE items SET json = ? WHERE key = ?");
                            set.bind(1, d.dump()).bind(2, c->itemKey).step();
                        }
                        overlayPluginChanges(c->itemKey);
                    } else if (c->kind == K::Trash) {
                        removeObject("item", c->itemKey);  // in Zotero's trash: gone here, as a pull would
                    } else if (c->kind == K::DeleteNote) {
                        removeObject("note", c->itemKey);
                    }
                    break;
                }
                case S::Refused:
                case S::Cancelled:
                case S::Declined: withdrawPluginChange(*c, state, message); break;
            }
            prunePluginLog(c->pluginId);
        });
    });
}

int Library::discardPluginChanges(const std::string& pluginId) {
    return guarded([&] {
        int n = 0;
        atomically([&] {
            for (;;) {  // newest first; one at a time, as a withdrawal may take dependents with it
                Stmt st = db_.prepare(std::string("SELECT ") + kChangeColumns +
                                      " FROM plugin_changes WHERE pluginId = ? AND state = 'pending' ORDER BY seq DESC LIMIT 1");
                st.bind(1, pluginId);
                if (!st.step()) break;
                const PluginChange c = readChange(st);
                Stmt before = db_.prepare("SELECT count(*) FROM plugin_changes WHERE state = 'pending'");
                before.step();
                const int64_t was = before.integer(0);
                withdrawPluginChange(c, PluginChange::State::Cancelled, "");
                Stmt after = db_.prepare("SELECT count(*) FROM plugin_changes WHERE state = 'pending'");
                after.step();
                n += static_cast<int>(was - after.integer(0));
            }
            prunePluginLog(pluginId);
        });
        return n;
    });
}

// ---- Scribble notebooks ------------------------------------------------------------------------

namespace {

ScribbleRecord readScribble(Stmt& st) {
    ScribbleRecord r;
    r.itemKey = st.text(0);
    r.attachmentKey = st.text(1);
    r.lib = st.integer(2);
    r.json = st.text(3);
    r.dirty = st.integer(4) != 0;
    r.createdHere = st.integer(5) != 0;
    r.updatedMs = st.integer(6);
    return r;
}

}  // namespace

std::optional<ScribbleRecord> Library::scribbleDoc(const std::string& itemKey) {
    return guarded([&]() -> std::optional<ScribbleRecord> {
        Stmt st = db_.prepare(
            "SELECT itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs FROM scribble_docs WHERE itemKey = ?");
        st.bind(1, itemKey);
        if (!st.step()) return std::nullopt;
        return readScribble(st);
    });
}

std::optional<ScribbleRecord> Library::scribbleByAttachmentKey(const std::string& attachmentKey) {
    return guarded([&]() -> std::optional<ScribbleRecord> {
        Stmt st = db_.prepare(
            "SELECT itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs FROM scribble_docs WHERE attachmentKey = ?");
        st.bind(1, attachmentKey);
        if (!st.step()) return std::nullopt;
        return readScribble(st);
    });
}

std::optional<AttachmentRecord> Library::scribbleAttachmentFor(const std::string& itemKey) {
    return guarded([&]() -> std::optional<AttachmentRecord> {
        Stmt st = db_.prepare(
            std::string("SELECT ") + kAttachmentColumns +
            " FROM attachments WHERE (parentKey = ?1 OR (parentKey = '' AND relationKey = ?1 AND relationKey != '')) "
            "AND filename = 'Scribbles.pdf' AND contentType = 'application/pdf' ORDER BY key LIMIT 1");
        st.bind(1, itemKey);
        auto v = readAttachments(st);
        if (v.empty()) return std::nullopt;
        return v[0];
    });
}

bool Library::isStandaloneAttachment(const std::string& itemKey) {
    return guarded([&] {
        Stmt a = db_.prepare("SELECT 1 FROM attachments WHERE key = ?1 AND parentKey = '' AND filename != 'Scribbles.pdf'");
        a.bind(1, itemKey);
        if (a.step()) return true;
        Stmt i = db_.prepare("SELECT 1 FROM items WHERE key = ?1 AND itemType = 'attachment'");
        i.bind(1, itemKey);
        return i.step();
    });
}

std::string Library::ensureScribbleAttachmentKey(const std::string& itemKey, int64_t lib) {
    return guarded([&] {
        if (auto existing = scribbleDoc(itemKey); existing && !existing->attachmentKey.empty()) return existing->attachmentKey;
        if (auto att = scribbleAttachmentFor(itemKey); att && !att->key.empty()) {
            atomically([&] {
                Stmt st = db_.prepare(
                    "INSERT INTO scribble_docs (itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs) "
                    "VALUES (?1, ?2, ?3, '{}', 0, 0, 0) "
                    "ON CONFLICT(itemKey) DO UPDATE SET attachmentKey = excluded.attachmentKey, lib = excluded.lib");
                st.bind(1, itemKey).bind(2, att->key).bind(3, att->lib).step();
            });
            return att->key;
        }
        const std::string key = freshKey();
        atomically([&] {
            Stmt st = db_.prepare(
                "INSERT INTO scribble_docs (itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs) "
                "VALUES (?1, ?2, ?3, '{}', 0, 1, 0) "
                "ON CONFLICT(itemKey) DO UPDATE SET attachmentKey = excluded.attachmentKey");
            st.bind(1, itemKey).bind(2, key).bind(3, lib).step();
        });
        return key;
    });
}

void Library::saveScribbleDoc(const std::string& itemKey, const std::string& attachmentKey, int64_t lib,
                              const std::string& json, bool dirty, int64_t nowMs) {
    guarded([&] {
        atomically([&] {
            const bool existedInZotero = attachment(attachmentKey).has_value();
            int64_t ts = nowMs;
            if (dirty) {
                if (auto prev = scribbleDoc(itemKey); prev && ts <= prev->updatedMs) ts = prev->updatedMs + 1;
            }
            Stmt st = db_.prepare(
                "INSERT INTO scribble_docs (itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) "
                "ON CONFLICT(itemKey) DO UPDATE SET attachmentKey = excluded.attachmentKey, lib = excluded.lib, "
                "json = excluded.json, dirty = excluded.dirty, updatedMs = excluded.updatedMs");
            st.bind(1, itemKey)
                .bind(2, attachmentKey)
                .bind(3, lib)
                .bind(4, json)
                .bind(5, dirty ? 1 : 0)
                .bind(6, existedInZotero ? 0 : 1)
                .bind(7, ts)
                .step();
        });
    });
}

std::vector<ScribbleRecord> Library::dirtyScribbles(int64_t lib) {
    return guarded([&] {
        std::vector<ScribbleRecord> out;
        Stmt st = db_.prepare(
            "SELECT itemKey, attachmentKey, lib, json, dirty, createdHere, updatedMs FROM scribble_docs WHERE dirty = 1" +
            (lib == kAllLibraries ? std::string{} : " AND lib = " + std::to_string(lib)) + " ORDER BY updatedMs");
        while (st.step()) out.push_back(readScribble(st));
        return out;
    });
}

void Library::recordScribbleAttachment(const std::string& itemKey, const std::string& attachmentKey, int64_t lib,
                                       int64_t version, bool standalone, const std::string& title) {
    guarded([&] {
        atomically([&] {
            const bool isStandalone = standalone || isStandaloneAttachment(itemKey);
            AttachmentRecord a;
            a.key = attachmentKey;
            a.parentKey = isStandalone ? std::string{} : itemKey;
            a.relationKey = isStandalone ? itemKey : std::string{};
            a.contentType = "application/pdf";
            a.filename = "Scribbles.pdf";
            a.title = title.empty() ? "Scribbles" : title;
            a.linkMode = "imported_file";
            a.state = AttachmentRecord::State::Remote;
            a.lib = lib;
            upsertAttachment(a);
            if (version > 0) setObjectVersion(attachmentKey, version);
            Stmt st = db_.prepare("UPDATE scribble_docs SET createdHere = 0, attachmentKey = ?2 WHERE itemKey = ?1");
            st.bind(1, itemKey).bind(2, attachmentKey).step();
        });
    });
}

void Library::invalidateCleanScribble(const std::string& attachmentKey) {
    guarded([&] {
        atomically([&] {
            Stmt st = db_.prepare("DELETE FROM scribble_docs WHERE attachmentKey = ? AND dirty = 0");
            st.bind(1, attachmentKey).step();
        });
    });
}

void Library::onRemoteAttachmentRemoved(const std::string& attachmentKey) {
    guarded([&] {
        atomically([&] {
            auto rec = scribbleByAttachmentKey(attachmentKey);
            if (!rec) return;
            if (!rec->dirty) {
                Stmt st = db_.prepare("DELETE FROM scribble_docs WHERE attachmentKey = ? AND dirty = 0");
                st.bind(1, attachmentKey).step();
            } else {
                // Keep unsent local scratchpad work under a fresh attachment key so the next push
                // creates a new Scribbles.pdf instead of failing against the deleted key.
                const std::string nextKey = freshKey();
                Stmt st = db_.prepare(
                    "UPDATE scribble_docs SET attachmentKey = ?2, createdHere = 1 WHERE itemKey = ?1");
                st.bind(1, rec->itemKey).bind(2, nextKey).step();
            }
        });
    });
}

void Library::markScribbleSynced(const std::string& itemKey, const std::string& attachmentKey, const std::string& md5,
                                 int64_t mtimeMs, int64_t version, const std::string& localPath, bool standalone,
                                 const std::string& title, int64_t expectedUpdatedMs) {
    guarded([&] {
        bool deletedMidUpload = false;
        int64_t lib = kMyLibrary;
        atomically([&] {
            auto rec = scribbleDoc(itemKey);
            if (!rec) {
                deletedMidUpload = true;
                if (auto old = attachment(attachmentKey)) lib = old->lib;
                else if (auto parentLib = libraryOf(itemKey)) lib = *parentLib;
                if (version > 0) {
                    setObjectVersion(attachmentKey, version);
                    Stmt st = db_.prepare(
                        "INSERT INTO attachment_trashes (key, lib, version) VALUES (?1, ?2, ?3) "
                        "ON CONFLICT(key) DO UPDATE SET lib = excluded.lib, version = excluded.version");
                    st.bind(1, attachmentKey).bind(2, lib).bind(3, version).step();
                }
                if (attachment(attachmentKey)) removeObject("attachment", attachmentKey);
                return;
            }
            lib = rec->lib;
            const bool isStandalone = standalone || isStandaloneAttachment(itemKey);
            Stmt st = db_.prepare(
                "UPDATE scribble_docs SET dirty = CASE WHEN ?3 <= 0 OR updatedMs = ?3 THEN 0 ELSE 1 END, "
                "createdHere = 0, attachmentKey = ?2 WHERE itemKey = ?1");
            st.bind(1, itemKey).bind(2, attachmentKey).bind(3, expectedUpdatedMs).step();
            AttachmentRecord a;
            a.key = attachmentKey;
            a.parentKey = isStandalone ? std::string{} : itemKey;
            a.relationKey = isStandalone ? itemKey : std::string{};
            a.contentType = "application/pdf";
            a.filename = "Scribbles.pdf";
            a.title = title.empty() ? "Scribbles" : title;
            a.linkMode = "imported_file";
            a.md5 = md5;
            a.mtime = mtimeMs;
            a.localPath = localPath;
            a.state = localPath.empty() ? AttachmentRecord::State::Remote : AttachmentRecord::State::Local;
            a.lib = lib;
            upsertAttachment(a);
            if (version > 0) setObjectVersion(attachmentKey, version);
        });
        if (deletedMidUpload && !localPath.empty()) deleteDownloadedCopy(attachmentKey, localPath);
    });
}

void Library::deleteScribbleDoc(const std::string& itemKey) {
    guarded([&] {
        std::string unlinkKey, unlinkPath;
        atomically([&] {
            std::string attKey;
            if (auto rec = scribbleDoc(itemKey)) attKey = rec->attachmentKey;
            if (attKey.empty()) {
                if (auto att = scribbleAttachmentFor(itemKey)) attKey = att->key;
            }
            Stmt st = db_.prepare("DELETE FROM scribble_docs WHERE itemKey = ?");
            st.bind(1, itemKey).step();
            if (!attKey.empty()) {
                if (auto att = attachment(attKey)) {
                    if (att->lib == kMyLibrary || libraryEditable(att->lib)) {
                        unlinkKey = attKey;
                        unlinkPath = att->localPath;
                        const int64_t ver = objectVersion(attKey);
                        if (ver > 0) {
                            Stmt qt = db_.prepare(
                                "INSERT INTO attachment_trashes (key, lib, version) VALUES (?1, ?2, ?3) "
                                "ON CONFLICT(key) DO UPDATE SET lib = excluded.lib, version = excluded.version");
                            qt.bind(1, attKey).bind(2, att->lib).bind(3, ver).step();
                        }
                        Stmt delAnn = db_.prepare("DELETE FROM annotations WHERE parentKey = ?");
                        delAnn.bind(1, attKey).step();
                        Stmt delAtt = db_.prepare("DELETE FROM attachments WHERE key = ?");
                        delAtt.bind(1, attKey).step();
                        Stmt delVer = db_.prepare("DELETE FROM object_versions WHERE key = ?");
                        delVer.bind(1, attKey).step();
                        touch(itemKey);
                    }
                }
            }
        });
        if (!unlinkPath.empty()) deleteDownloadedCopy(unlinkKey, unlinkPath);
    });
}

bool Library::trashAttachment(const std::string& attachmentKey) {
    return guarded([&]() -> bool {
        auto att = attachment(attachmentKey);
        if (!att) return false;
        if (att->lib != kMyLibrary && !libraryEditable(att->lib)) return false;
        std::vector<std::pair<std::string, std::string>> toUnlink;
        auto trashOne = [&](const AttachmentRecord& target) {
            const int64_t ver = objectVersion(target.key);
            if (!target.localPath.empty()) toUnlink.emplace_back(target.key, target.localPath);
            Stmt delSc = db_.prepare("DELETE FROM scribble_docs WHERE attachmentKey = ?");
            delSc.bind(1, target.key).step();
            if (ver > 0) {
                Stmt st = db_.prepare(
                    "INSERT INTO attachment_trashes (key, lib, version) VALUES (?1, ?2, ?3) "
                    "ON CONFLICT(key) DO UPDATE SET lib = excluded.lib, version = excluded.version");
                st.bind(1, target.key).bind(2, target.lib).bind(3, ver).step();
            }
            // Clean up child annotations and per-attachment reading state so nothing orphans or blocks sync.
            Stmt delAnnVer = db_.prepare("DELETE FROM object_versions WHERE key IN (SELECT key FROM annotations WHERE parentKey = ?)");
            delAnnVer.bind(1, target.key).step();
            Stmt delAnn = db_.prepare("DELETE FROM annotations WHERE parentKey = ?");
            delAnn.bind(1, target.key).step();
            Stmt delFr = db_.prepare("DELETE FROM file_reading WHERE attachmentKey = ?");
            delFr.bind(1, target.key).step();
            Stmt delRp = db_.prepare("DELETE FROM reading_positions WHERE attachmentKey = ?");
            delRp.bind(1, target.key).step();
            Stmt delTr = db_.prepare("DELETE FROM tracked_attachments WHERE key = ?");
            delTr.bind(1, target.key).step();
            Stmt delBm = db_.prepare("DELETE FROM meta WHERE key = 'bookmarks:' || ?");
            delBm.bind(1, target.key).step();
            Stmt delRs = db_.prepare("DELETE FROM reading_state WHERE attachmentKey = ?");
            delRs.bind(1, target.key).step();
            const std::string parent = itemOfAttachment(target.key);
            Stmt delAtt = db_.prepare("DELETE FROM attachments WHERE key = ?");
            delAtt.bind(1, target.key).step();
            Stmt delVer = db_.prepare("DELETE FROM object_versions WHERE key = ?");
            delVer.bind(1, target.key).step();
            touch(parent);
            if (target.parentKey.empty()) removeObject("item", target.key);
        };
        atomically([&] {
            if (att->parentKey.empty()) {
                Stmt delItemSc = db_.prepare("DELETE FROM scribble_docs WHERE itemKey = ?");
                delItemSc.bind(1, attachmentKey).step();
                if (auto comp = scribbleAttachmentFor(attachmentKey); comp && comp->key != attachmentKey) {
                    if (comp->lib == kMyLibrary || libraryEditable(comp->lib)) trashOne(*comp);
                }
            }
            trashOne(*att);
        });
        for (const auto& [k, path] : toUnlink) deleteDownloadedCopy(k, path);
        return true;
    });
}

std::vector<PendingAttachmentTrash> Library::pendingAttachmentTrashes(int64_t lib) {
    return guarded([&] {
        std::vector<PendingAttachmentTrash> out;
        Stmt st = db_.prepare("SELECT key, lib, version FROM attachment_trashes" +
                              (lib == kAllLibraries ? std::string{} : " WHERE lib = " + std::to_string(lib)) +
                              " ORDER BY key");
        while (st.step()) out.push_back({st.text(0), st.integer(1), st.integer(2)});
        return out;
    });
}

std::optional<PendingAttachmentTrash> Library::pendingAttachmentTrash(const std::string& key) {
    return guarded([&]() -> std::optional<PendingAttachmentTrash> {
        Stmt st = db_.prepare("SELECT key, lib, version FROM attachment_trashes WHERE key = ?");
        st.bind(1, key);
        if (!st.step()) return std::nullopt;
        return PendingAttachmentTrash{st.text(0), st.integer(1), st.integer(2)};
    });
}

void Library::clearAttachmentTrash(const std::string& key) {
    guarded([&] {
        Stmt st = db_.prepare("DELETE FROM attachment_trashes WHERE key = ?");
        st.bind(1, key).step();
    });
}

void Library::updateAttachmentTrashVersion(const std::string& key, int64_t version) {
    guarded([&] {
        Stmt st = db_.prepare("UPDATE attachment_trashes SET version = ?1 WHERE key = ?2");
        st.bind(1, version).bind(2, key).step();
    });
}

}  // namespace zk
