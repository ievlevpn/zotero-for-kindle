#include "net/write_guard.h"

#include "core/log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <iterator>
#include <regex>
#include <set>

namespace zk {

namespace {

// The URL's path without scheme, host and query: "https://h:1/a/b?c" -> "/a/b".
std::string pathOf(const std::string& url) {
    size_t start = 0;
    if (size_t scheme = url.find("://"); scheme != std::string::npos) {
        start = url.find('/', scheme + 3);
        if (start == std::string::npos) return "/";
    }
    size_t end = url.find_first_of("?#", start);
    return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

bool isZoteroApi(const std::string& url) { return url.rfind("https://api.zotero.org/", 0) == 0; }

// The URL's query: "https://h/a?b=c#d" -> "b=c".
std::string queryOf(const std::string& url) {
    size_t q = url.find('?');
    if (q == std::string::npos) return {};
    size_t end = url.find('#', q);
    return url.substr(q + 1, end == std::string::npos ? std::string::npos : end - q - 1);
}

using IsAnnotation = std::function<bool(const std::string&)>;

// The library a request writes to (/users/<id>: 0, /groups/<id>: the group), and whether a key is
// that library's: with no LibraryOf, every key counts as My Library's.
struct Scope {
    int64_t lib = 0;
    const WriteGuard::LibraryOf* libraryOf = nullptr;
    bool has(const std::string& key) const { return has(key, lib); }
    bool has(const std::string& key, int64_t in) const {
        if (!libraryOf || !*libraryOf) return in == 0;
        auto l = (*libraryOf)(key);
        return l && *l == in;
    }
};

// Sent against a version: If-Unmodified-Since-Version: <number>.
bool versioned(const HttpRequest& req) {
    static const std::regex version(R"(^\d+$)");
    for (const auto& [name, value] : req.headers)
        if (name == "If-Unmodified-Since-Version" && std::regex_match(value, version)) return true;
    return false;
}

// Why `DELETE /users/<id>/items?itemKey=K1,K2` must not go out, or empty if every key is an annotation.
std::string bulkDeleteRefusal(const std::string& query, const IsAnnotation& isAnnotation) {
    static const std::regex keys(R"(^itemKey=([A-Z0-9]{8}(,[A-Z0-9]{8})*)$)");
    std::smatch match;
    if (!std::regex_match(query, match, keys)) return "DELETE needs exactly one itemKey= list";
    const std::string list = match[1].str();
    for (size_t i = 0; i < list.size(); i += 9) {
        const std::string key = list.substr(i, 8);
        if (!isAnnotation(key)) return "item " + key + " is not an annotation";
    }
    return {};
}

// POST /users/<id>/settings: only {"lastPageIndex_u_<file key>": {"value": <page or CFI>, "version": n}},
// or lastPageIndex_g<groupID>_<file key> for a file of that group (Zotero keeps a group file's
// position in the user's own settings, so a read-only group's too).
std::string settingsRefusal(const HttpRequest& req, const IsAnnotation& isAttachment, const Scope& scope) {
    if (!isAttachment) return "settings are not writable here";
    if (!queryOf(req.url).empty()) return "POST settings with a query";
    auto body = nlohmann::json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.empty()) return "POST settings body is not a non-empty object";
    static const std::regex positionKey(R"(^lastPageIndex_(u|g([1-9]\d{0,17}))_([A-Z0-9]{8})$)");
    for (const auto& [key, setting] : body.items()) {
        std::smatch match;
        if (!std::regex_match(key, match, positionKey)) return "setting " + key + " is not a reading position";
        const int64_t lib = match[1].str() == "u" ? 0 : std::stoll(match[2].str());
        if (!isAttachment(match[3].str()) || !scope.has(match[3].str(), lib))
            return "setting " + key + " is not for a file of " + (lib == 0 ? std::string("this library") : "group " + std::to_string(lib));
        if (!setting.is_object()) return "setting " + key + " is not an object";
        for (const auto& [field, v] : setting.items())
            if (field != "value" && field != "version") return "setting " + key + " has field " + field;
        // Always against the version it is based on (never a blind overwrite).
        if (!setting.contains("version") || !setting["version"].is_number_unsigned())
            return "setting " + key + " has no version";
        // A page index, or a CFI.
        const auto& value = setting.contains("value") ? setting["value"] : nlohmann::json();
        const bool page = value.is_number_unsigned();
        const bool cfi = value.is_string() && value.get<std::string>().rfind("/", 0) == 0 &&
                         value.get<std::string>().size() <= 2048;
        if (!page && !cfi) return "setting " + key + " has no position value";
    }
    return {};
}

bool isKey(const nlohmann::json& v) {
    static const std::regex key(R"(^[A-Z0-9]{8}$)");
    return v.is_string() && std::regex_match(v.get<std::string>(), key);
}

// The pending change of that kind on the key that `match` accepts, or null.
const PluginChange* pendingOf(const PluginChangeShape& shape, PluginChange::Kind kind,
                              const std::function<bool(const PluginChange&)>& match = nullptr) {
    for (const auto& c : shape.pending)
        if (c.kind == kind && c.state == PluginChange::State::Pending && (!match || match(c))) return &c;
    return nullptr;
}

// Sent against the version the library knows the object at (Zotero's copy), and no other.
std::string againstVersion(const HttpRequest& req, const std::string& key, const PluginChangeShape& shape) {
    for (const auto& [name, value] : req.headers)
        if (name == "If-Unmodified-Since-Version")
            return shape.version > 0 && value == std::to_string(shape.version)
                       ? std::string{}
                       : "item " + key + " sent against version " + value + ", not " + std::to_string(shape.version);
    return "item " + key + " without If-Unmodified-Since-Version";
}

// PATCH /users/<id>/items/<key> of a regular item: only {"tags": [{"tag": …, "type": n}, …]}, against
// the item's version, adding or removing one tag name and keeping the others: the tag of a pending
// read mark (added if read), or of a pending plugin AddTag (added) / RemoveTag (taken off).
std::string tagsRefusal(const HttpRequest& req, const std::string& key, const WriteGuard::ItemTags& itemTags,
                        const WriteGuard::PluginChanges& pluginChanges) {
    if (!itemTags) return "item " + key + " is not an annotation";
    const auto have = itemTags(key);
    if (!have) return "item " + key + " is not an item of this library";
    if (req.method != "PATCH") return "item " + key + ": only PATCH of its tags";
    if (!queryOf(req.url).empty()) return "PATCH item with a query";
    if (!versioned(req)) return "PATCH item " + key + " without If-Unmodified-Since-Version";
    const auto shape = pluginChanges ? pluginChanges(key) : std::nullopt;
    if (!shape) return "item " + key + ": no read mark or plugin change pending";
    if (std::string why = againstVersion(req, key, *shape); !why.empty()) return why;
    auto body = nlohmann::json::parse(req.body, nullptr, false);
    if (!body.is_object() || body.size() != 1 || !body.contains("tags") || !body["tags"].is_array())
        return "PATCH item " + key + " changes more than its tags";
    std::set<std::string> after;
    for (const auto& t : body["tags"]) {
        if (!t.is_object() || !t.contains("tag") || !t["tag"].is_string() || t["tag"].get<std::string>().empty())
            return "PATCH item " + key + " has a malformed tag";
        for (const auto& [field, v] : t.items())
            if (field != "tag" && !(field == "type" && v.is_number_unsigned()))
                return "PATCH item " + key + " has tag field " + field;
        after.insert(t["tag"].get<std::string>());
    }
    const std::set<std::string> before(have->begin(), have->end());
    std::vector<std::string> changed;
    std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(changed));
    if (changed.size() != 1) return "PATCH item " + key + " changes " + std::to_string(changed.size()) + " tags, not one";
    const std::string& tag = changed[0];
    const bool added = after.count(tag) > 0;
    for (const auto& [markTag, read] : shape->readMarks)
        if (markTag == tag && read == added) return {};
    if (pendingOf(*shape, added ? PluginChange::Kind::AddTag : PluginChange::Kind::RemoveTag,
                  [&](const PluginChange& c) { return c.value == tag; }))
        return {};
    return "PATCH item " + key + ": nothing pending " + (added ? "adds" : "takes off") + " the tag " + tag;
}

// The fields a plugin's new item may carry: what Library makes of zk.zotero.createItem's fields.
bool createField(const std::string& f) {
    static const std::set<std::string> fields = {
        "key", "version", "itemType", "title", "creators", "date", "url", "abstractNote", "publicationTitle",
        "bookTitle", "proceedingsTitle", "websiteTitle", "blogTitle", "repository", "encyclopediaTitle",
        "dictionaryTitle", "DOI", "ISBN", "archiveID", "extra", "collections", "tags"};
    return fields.count(f) > 0;
}

// POST /items, one object that isn't an annotation: a plugin's pending CreateItem or AddNote, exactly.
std::string pluginPostRefusal(const nlohmann::json& obj, const WriteGuard::PluginChanges& pluginChanges, const Scope& scope) {
    using K = PluginChange::Kind;
    if (!pluginChanges) return "POST object is not an annotation";
    if (!obj.contains("key") || !isKey(obj["key"])) return "POST of a new item without its key";
    const std::string key = obj["key"].get<std::string>();
    const auto shape = pluginChanges(key);
    if (!shape) return "item " + key + ": no plugin change pending";
    // Version 0 says "new": Zotero then refuses (412) a key it already has instead of overwriting it.
    if (!obj.contains("version") || !obj["version"].is_number_integer() || obj["version"].get<int64_t>() != 0)
        return "item " + key + ": a plugin's POST is of a new object (version 0)";
    const std::string type = obj.contains("itemType") && obj["itemType"].is_string() ? obj["itemType"].get<std::string>() : "";
    if (type == "note") {
        for (const auto& [field, v] : obj.items())
            if (field != "key" && field != "version" && field != "itemType" && field != "parentItem" && field != "note")
                return "note " + key + " has field " + field;
        if (!obj.contains("parentItem") || !isKey(obj["parentItem"]) || !obj.contains("note") || !obj["note"].is_string())
            return "note " + key + " is not a child note";
        const std::string parent = obj["parentItem"].get<std::string>(), html = obj["note"].get<std::string>();
        if (!scope.has(parent)) return "note " + key + " goes on an item of another library";
        if (!pendingOf(*shape, K::AddNote, [&](const PluginChange& c) { return c.parentKey == parent && c.value == html; }))
            return "note " + key + " is not the note a plugin is adding";
        return {};
    }
    if (type.empty() || type == "attachment" || type == "annotation") return "item " + key + " has item type '" + type + "'";
    if (!pendingOf(*shape, K::CreateItem)) return "item " + key + " is not an item a plugin is creating";
    for (const auto& [field, v] : obj.items())
        if (!createField(field)) return "item " + key + " has field " + field;
    if (!obj.contains("title") || !obj["title"].is_string()) return "item " + key + " has no title";
    if (obj.contains("collections")) {
        if (!obj["collections"].is_array()) return "item " + key + ": collections is not a list";
        for (const auto& c : obj["collections"]) {
            if (!isKey(c)) return "item " + key + " has a malformed collection";
            if (!scope.has(c.get<std::string>())) return "item " + key + " goes into a collection of another library";
        }
    }
    if (obj.contains("tags")) {
        if (!obj["tags"].is_array()) return "item " + key + ": tags is not a list";
        for (const auto& t : obj["tags"]) {
            if (!t.is_object() || t.size() != 1 || !t.contains("tag") || !t["tag"].is_string() ||
                t["tag"].get<std::string>().empty())
                return "item " + key + " has a malformed tag";
        }
    }
    if (obj.contains("creators")) {
        if (!obj["creators"].is_array()) return "item " + key + ": creators is not a list";
        for (const auto& c : obj["creators"]) {
            if (!c.is_object()) return "item " + key + " has a malformed creator";
            for (const auto& [field, v] : c.items())
                if ((field != "creatorType" && field != "firstName" && field != "lastName" && field != "name") || !v.is_string())
                    return "item " + key + " has creator field " + field;
        }
    }
    // Exactly what the pending change holds.
    nlohmann::json sent = obj;
    sent.erase("key");
    sent.erase("version");
    if (sent != nlohmann::json::parse(shape->data, nullptr, false))
        return "item " + key + " is not what the plugin's change holds";
    return {};
}

// PATCH /items/<key> of `collections` (one key in or out) or `deleted` (the trash), for a pending
// plugin change of the item; against its version.
std::string pluginPatchRefusal(const HttpRequest& req, const std::string& key, const nlohmann::json& body,
                               const WriteGuard::PluginChanges& pluginChanges, const Scope& scope) {
    using K = PluginChange::Kind;
    if (!pluginChanges) return "PATCH item " + key + " changes more than its tags";
    const auto shape = pluginChanges(key);
    if (!shape || !shape->item) return "item " + key + ": no plugin change pending";
    if (req.method != "PATCH") return "item " + key + ": only PATCH";
    if (!queryOf(req.url).empty()) return "PATCH item with a query";
    if (!versioned(req)) return "PATCH item " + key + " without If-Unmodified-Since-Version";
    if (std::string why = againstVersion(req, key, *shape); !why.empty()) return why;
    if (body.contains("deleted")) {
        if (body["deleted"] != 1) return "PATCH item " + key + ": deleted is not 1";
        if (!pendingOf(*shape, K::Trash)) return "item " + key + " is not being moved to the trash";
        return {};
    }
    const nlohmann::json& list = body["collections"];
    if (!list.is_array()) return "PATCH item " + key + ": collections is not a list";
    std::set<std::string> after;
    for (const auto& c : list) {
        if (!isKey(c)) return "PATCH item " + key + " has a malformed collection";
        if (!scope.has(c.get<std::string>())) return "PATCH item " + key + " names a collection of another library";
        if (!after.insert(c.get<std::string>()).second) return "PATCH item " + key + " names a collection twice";
    }
    const std::set<std::string> before(shape->collections.begin(), shape->collections.end());
    std::vector<std::string> changed;
    std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(changed));
    if (changed.size() != 1)
        return "PATCH item " + key + " changes " + std::to_string(changed.size()) + " collections, not one";
    const std::string& coll = changed[0];
    const bool added = after.count(coll) > 0;
    if (!pendingOf(*shape, added ? K::AddToCollection : K::RemoveFromCollection,
                   [&](const PluginChange& c) { return c.value == coll; }))
        return "PATCH item " + key + ": no plugin change " + (added ? "adds it to " : "takes it out of ") + coll;
    return {};
}

// DELETE /items/<key> of a note: only one the plugin deleting it added; against its version.
std::string pluginDeleteRefusal(const HttpRequest& req, const std::string& key,
                                const WriteGuard::PluginChanges& pluginChanges) {
    if (!pluginChanges) return "item " + key + " is not an annotation";
    const auto shape = pluginChanges(key);
    if (!shape || !shape->note) return "item " + key + " is not an annotation or a note a plugin is deleting";
    if (shape->createdBy.empty()) return "note " + key + " was not added by a plugin";
    if (!pendingOf(*shape, PluginChange::Kind::DeleteNote,
                   [&](const PluginChange& c) { return c.pluginId == shape->createdBy; }))
        return "note " + key + " is not being deleted by the plugin that added it";
    if (!versioned(req)) return "DELETE note " + key + " without If-Unmodified-Since-Version";
    return againstVersion(req, key, *shape);
}

// POST /items, a new Scribbles.pdf attachment object (version 0, imported_file, application/pdf):
// either a child of a non-attachment parent item, or top-level (no parentItem) tagged
// "zk-scribbles" with relations["dc:relation"] pointing to a known standalone PDF in the same library.
std::string scribbleAttachmentPostRefusal(const nlohmann::json& obj, const std::string& itemsPathStr,
                                          const IsAnnotation& isScribble, const IsAnnotation& isStandalonePdf,
                                          const Scope& scope) {
    if (!isScribble) return "POST object is not an annotation";
    if (!obj.contains("key") || !isKey(obj["key"])) return "Scribbles attachment without key";
    const std::string key = obj["key"].get<std::string>();
    if (!isScribble(key) || !scope.has(key)) return "attachment " + key + " is not a scribble notebook of this library";
    if (!obj.contains("version") || !obj["version"].is_number_integer() || obj["version"].get<int64_t>() != 0)
        return "attachment " + key + " must be created with version 0";
    if (obj.value("linkMode", "") != "imported_file") return "attachment " + key + " linkMode must be imported_file";
    if (obj.value("contentType", "") != "application/pdf") return "attachment " + key + " contentType must be application/pdf";
    if (obj.value("filename", "") != "Scribbles.pdf") return "attachment " + key + " filename must be Scribbles.pdf";

    auto hasSingleScribbleTag = [](const nlohmann::json& tags) {
        return tags.is_array() && tags.size() == 1 && tags[0].is_object() && tags[0].size() == 1 &&
               tags[0].value("tag", "") == "zk-scribbles";
    };

    if (obj.contains("parentItem")) {
        if (!isKey(obj["parentItem"])) return "attachment " + key + " has invalid parentItem";
        const std::string parent = obj["parentItem"].get<std::string>();
        if (!scope.has(parent)) return "attachment " + key + " has parentItem in another library";
        if (isStandalonePdf && isStandalonePdf(parent))
            return "attachment " + key + " cannot have standalone attachment " + parent + " as parentItem";
        if (obj.value("title", "") != "Scribbles") return "attachment " + key + " title must be Scribbles";
        for (const auto& [field, v] : obj.items()) {
            if (field == "key" || field == "version" || field == "itemType" || field == "parentItem" ||
                field == "linkMode" || field == "contentType" || field == "filename" || field == "title")
                continue;
            if (field == "tags" && ((v.is_array() && v.empty()) || hasSingleScribbleTag(v))) continue;
            return "attachment " + key + " has disallowed field " + field;
        }
        return {};
    }

    // Top-level Scribbles.pdf for a standalone PDF: linked via relations["dc:relation"].
    const std::string title = obj.contains("title") && obj["title"].is_string() ? obj["title"].get<std::string>() : "";
    if (title.rfind("Scribbles", 0) != 0) return "top-level Scribbles attachment " + key + " has invalid title";
    if (!obj.contains("tags") || !hasSingleScribbleTag(obj["tags"]))
        return "top-level Scribbles attachment " + key + " must be tagged zk-scribbles";
    if (!obj.contains("relations") || !obj["relations"].is_object() || obj["relations"].size() != 1 ||
        !obj["relations"].contains("dc:relation") || !obj["relations"]["dc:relation"].is_string())
        return "top-level Scribbles attachment " + key + " must carry relations.dc:relation";

    // Match the exact /users/<id> or /groups/<id> prefix of the POST request URL.
    static const std::regex libPrefixRe(R"(^/(users|groups)/(\d+)/items/?$)");
    std::smatch pm;
    if (!std::regex_match(itemsPathStr, pm, libPrefixRe))
        return "top-level Scribbles attachment " + key + " on unexpected path";
    const std::string expectedPrefix = "http://zotero.org/" + pm[1].str() + "/" + pm[2].str() + "/items/";
    const std::string relUri = obj["relations"]["dc:relation"].get<std::string>();
    if (relUri.rfind(expectedPrefix, 0) != 0)
        return "top-level Scribbles attachment " + key + " relation targets another library";
    const std::string targetKey = relUri.substr(expectedPrefix.size());
    static const std::regex keyRe(R"(^[A-Z0-9]{8}$)");
    if (!std::regex_match(targetKey, keyRe) || !scope.has(targetKey))
        return "top-level Scribbles attachment " + key + " relation target is not in this library";
    if (!isStandalonePdf || !isStandalonePdf(targetKey))
        return "top-level Scribbles attachment " + key + " relation target " + targetKey + " is not a standalone PDF";

    for (const auto& [field, v] : obj.items()) {
        if (field == "key" || field == "version" || field == "itemType" || field == "linkMode" ||
            field == "contentType" || field == "filename" || field == "title" || field == "tags" ||
            field == "relations")
            continue;
        return "attachment " + key + " has disallowed field " + field;
    }
    return {};
}

bool hasUploadMatchHeader(const HttpRequest& req) {
    for (const auto& [name, value] : req.headers)
        if ((name == "If-None-Match" || name == "If-Match") && !value.empty()) return true;
    return false;
}

bool isLowerHexMd5(const std::string& s) {
    if (s.size() != 32) return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// WebDAV file uploads put <key>.zip and <key>.prop on the WebDAV server, then notify Zotero API
// of the new md5 and mtime via PATCH /users/<id>/items/<key> with If-Unmodified-Since-Version.
// Allow that narrow metadata-only PATCH strictly for known Scribbles.pdf attachments.
std::string scribbleMetadataPatchRefusal(const HttpRequest& req, const std::string& key, const nlohmann::json& body,
                                         const std::string& query, const IsAnnotation& isScribble, const Scope& scope) {
    if (req.method != "PATCH") return "scribble metadata " + key + ": only PATCH";
    if (!query.empty()) return "PATCH scribble metadata with a query";
    if (!isScribble || !isScribble(key)) return "item " + key + " is not a Scribbles attachment";
    if (!scope.has(key)) return "scribble attachment " + key + " is not an item of this library";
    if (!versioned(req)) return "PATCH scribble metadata " + key + " without If-Unmodified-Since-Version";
    if (!body["md5"].is_string() || !isLowerHexMd5(body["md5"].get<std::string>()))
        return "PATCH scribble metadata " + key + ": md5 must be 32 lowercase hex chars";
    if (!body["mtime"].is_number_integer() || body["mtime"].get<int64_t>() < 0)
        return "PATCH scribble metadata " + key + ": mtime must be a non-negative integer";
    return {};
}

// Why the request must not go out, or empty if it may.
std::string refusal(const HttpRequest& req, const IsAnnotation& anyAnnotation, const IsAnnotation& isAttachment,
                    const WriteGuard::ItemTags& anyItemTags, const WriteGuard::PluginChanges& anyPluginChanges,
                    const WriteGuard::LibraryOf& libraryOf, const std::function<bool(int64_t)>& groupWritable,
                    const IsAnnotation& annotationEditable, const IsAnnotation& isScribble,
                    const IsAnnotation& isStandalonePdf, const WriteGuard::PendingTrashVersion& pendingTrashVersion,
                    const std::string& webdavBase, const std::function<bool(const std::string&)>& consumeUploadUrl) {
    const std::string& m = req.method;
    if (m == "GET" || m == "HEAD" || m == "PROPFIND")
        return req.body.empty() ? std::string{} : m + " with a body";  // curl would send it as a POST
    if (!isZoteroApi(req.url)) {
        if (isScribble && m == "PUT" && !webdavBase.empty() && req.url.rfind(webdavBase, 0) == 0) {
            static const std::regex davFile(R"(^([A-Z0-9]{8})\.(zip|prop)$)");
            std::smatch dm;
            const std::string tail = req.url.substr(webdavBase.size());
            Scope myLib{0, &libraryOf};
            if (std::regex_match(tail, dm, davFile) && isScribble(dm[1].str()) && myLib.has(dm[1].str(), 0))
                return {};
        }
        if (isScribble && m == "POST" && consumeUploadUrl && consumeUploadUrl(req.url)) return {};
        return m + " outside the Zotero API";
    }

    static const std::regex itemPath(R"(^/(?:users|groups)/\d+/items/([A-Z0-9]{8})/?$)");
    static const std::regex itemFilePath(R"(^/(?:users|groups)/\d+/items/([A-Z0-9]{8})/file/?$)");
    static const std::regex itemsPath(R"(^/(?:users|groups)/\d+/items/?$)");
    static const std::regex groupPath(R"(^/groups/([1-9]\d{0,17})/)");
    const std::string path = pathOf(req.url);
    const std::string query = queryOf(req.url);
    std::smatch match;
    // A group's library: only one the Kindle may edit, and only its own objects.
    Scope scope{0, &libraryOf};
    if (std::regex_search(path, match, groupPath)) {
        scope.lib = std::stoll(match[1].str());
        if (!libraryOf || !groupWritable || !groupWritable(scope.lib))
            return "group " + std::to_string(scope.lib) + " is not writable from the Kindle";
    } else if (path.rfind("/groups", 0) == 0) {
        return m + " " + path + " is not an allowed write";
    }
    // The rules below see only the objects of the library written to.
    // In a group, only the user's own annotations (another member's are theirs alone).
    const IsAnnotation isAnnotation = [&](const std::string& key) {
        return anyAnnotation(key) && scope.has(key) && (scope.lib == 0 || (annotationEditable && annotationEditable(key)));
    };
    const WriteGuard::ItemTags itemTags =
        !anyItemTags ? WriteGuard::ItemTags()
                     : [&](const std::string& key) -> std::optional<std::vector<std::string>> {
                           if (!scope.has(key)) return std::nullopt;
                           return anyItemTags(key);
                       };
    const WriteGuard::PluginChanges pluginChanges =
        !anyPluginChanges ? WriteGuard::PluginChanges()
                          : [&](const std::string& key) -> std::optional<PluginChangeShape> {
                                if (!scope.has(key)) return std::nullopt;
                                return anyPluginChanges(key);
                            };
    if (m == "DELETE") {
        if (!req.body.empty()) return "DELETE with a body";
        if (std::regex_match(path, match, itemPath) && query.empty())
            return isAnnotation(match[1].str()) ? std::string{} : pluginDeleteRefusal(req, match[1].str(), pluginChanges);
        if (std::regex_match(path, itemsPath)) return bulkDeleteRefusal(query, isAnnotation);
        return "DELETE " + path + " is not an allowed write";
    }
    if ((m == "PUT" || m == "PATCH") && std::regex_match(path, match, itemPath)) {
        const std::string key = match[1].str();
        if (isAnnotation(key)) return {};
        auto body = nlohmann::json::parse(req.body, nullptr, false);
        if (body.is_object() && body.size() == 1 && body.contains("deleted") && pendingTrashVersion) {
            if (auto ver = pendingTrashVersion(key); ver && *ver > 0) {
                if (m != "PATCH") return "attachment " + key + ": only PATCH";
                if (!query.empty()) return "PATCH attachment with a query";
                if (!scope.has(key)) return "attachment " + key + " is not an item of this library";
                if (body["deleted"] != 1) return "PATCH attachment " + key + ": deleted is not 1";
                if (!versioned(req)) return "PATCH attachment " + key + " without If-Unmodified-Since-Version";
                for (const auto& [name, value] : req.headers)
                    if (name == "If-Unmodified-Since-Version")
                        return value == std::to_string(*ver)
                                   ? std::string{}
                                   : "attachment " + key + " sent against version " + value + ", not " + std::to_string(*ver);
                return "PATCH attachment " + key + " without If-Unmodified-Since-Version";
            }
        }
        if (body.is_object() && body.size() == 2 && body.contains("md5") && body.contains("mtime"))
            return scribbleMetadataPatchRefusal(req, key, body, query, isScribble, scope);
        if (body.is_object() && body.size() == 1 && (body.contains("collections") || body.contains("deleted")))
            return pluginPatchRefusal(req, key, body, pluginChanges, scope);
        return tagsRefusal(req, key, itemTags, pluginChanges);
    }
    if (m == "POST" && std::regex_match(path, match, itemFilePath) && query.empty()) {
        const std::string key = match[1].str();
        if (isScribble && isScribble(key) && scope.has(key) && hasUploadMatchHeader(req)) return {};
        return "POST " + path + " is not an allowed scribble file upload";
    }
    static const std::regex settingsPath(R"(^/users/\d+/settings/?$)");
    if (m == "POST" && std::regex_match(path, settingsPath)) return settingsRefusal(req, isAttachment, scope);
    if (m == "POST" && std::regex_match(path, itemsPath)) {
        auto body = nlohmann::json::parse(req.body, nullptr, false);
        if (!body.is_array()) return "POST body is not a JSON array";
        for (const auto& obj : body) {
            if (!obj.is_object()) return "POST body holds a non-object";
            auto type = obj.find("itemType");
            if (type != obj.end() && *type == "attachment" && isScribble) {
                if (!versioned(req)) return "POST of Scribbles attachment without If-Unmodified-Since-Version";
                if (std::string why = scribbleAttachmentPostRefusal(obj, path, isScribble, isStandalonePdf, scope);
                    !why.empty())
                    return why;
                continue;
            }
            if (type == obj.end() || *type != "annotation") {
                if (!versioned(req)) return "POST of a plugin's object without If-Unmodified-Since-Version";
                if (std::string why = pluginPostRefusal(obj, pluginChanges, scope); !why.empty()) return why;
                continue;
            }
            // A new annotation goes on a file of the same library.
            if (obj.contains("parentItem") && obj["parentItem"].is_string() && !scope.has(obj["parentItem"].get<std::string>()))
                return "annotation on " + obj["parentItem"].get<std::string>() + ", a file of another library";
            if (!obj.contains("key")) continue;
            if (!obj["key"].is_string()) return "POST object has a non-string key";
            const std::string key = obj["key"].get<std::string>();
            if (!isAnnotation(key)) return "item " + key + " is not an annotation";
        }
        return {};
    }
    return m + " " + path + " is not an allowed write";
}

}  // namespace

WriteGuard::WriteGuard(Http& inner, std::function<bool(const std::string& key)> isAnnotation,
                       std::function<bool(const std::string& key)> isAttachment, ItemTags itemTags,
                       PluginChanges pluginChanges)
    : inner_(inner), isAnnotation_(std::move(isAnnotation)), isAttachment_(std::move(isAttachment)),
      itemTags_(std::move(itemTags)), pluginChanges_(std::move(pluginChanges)) {}

void WriteGuard::setScribbles(std::function<bool(const std::string& key)> isScribble, std::string webdavBase,
                              std::function<bool(const std::string& key)> isStandalonePdf) {
    isScribble_ = std::move(isScribble);
    isStandalonePdf_ = std::move(isStandalonePdf);
    if (!webdavBase.empty()) {
        if (webdavBase.back() != '/') webdavBase += '/';
        const std::string folder = "/zotero/";
        if (webdavBase.size() < folder.size() ||
            webdavBase.compare(webdavBase.size() - folder.size(), folder.size(), folder) != 0)
            webdavBase += "zotero/";
    }
    webdavBase_ = std::move(webdavBase);
}

void WriteGuard::allowUploadUrl(const std::string& url) {
    std::lock_guard<std::mutex> lock(uploadUrlMu_);
    authorizedUploadUrl_ = url;
}

bool WriteGuard::consumeUploadUrl(const std::string& url) {
    std::lock_guard<std::mutex> lock(uploadUrlMu_);
    if (authorizedUploadUrl_.empty() || authorizedUploadUrl_ != url) return false;
    authorizedUploadUrl_.clear();
    return true;
}

HttpResponse WriteGuard::send(const HttpRequest& req) {
    const std::string why =
        refusal(req, isAnnotation_, isAttachment_, itemTags_, pluginChanges_, libraryOf_, groupWritable_,
                annotationEditable_, isScribble_, isStandalonePdf_, pendingTrashVersion_, webdavBase_,
                [this](const std::string& u) { return consumeUploadUrl(u); });
    if (why.empty()) return inner_.send(req);
    log(LogLevel::Warn, "write guard refused %s %s: %s", req.method.c_str(), pathOf(req.url).c_str(), why.c_str());
    HttpResponse r;
    r.curlCode = -1;
    r.curlError = "blocked by write guard: " + why;
    return r;
}

}  // namespace zk
