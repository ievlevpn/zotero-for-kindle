#include "catalog/check.h"

#include "update/signature.h"

#include <nlohmann/json.hpp>

#include <unistd.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace zk::catalog {

const char* const kNoPlugins = "No plugins in the catalog yet.";
const char* const kRegistryFeed = "https://api.github.com/repos/ievlevpn/zotero-for-kindle-plugins/releases/latest";

namespace {

using nlohmann::json;
namespace fs = std::filesystem;

std::optional<std::string> readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeAtomic(const fs::path& p, const std::string& text) {
    static std::atomic<unsigned> counter{0};
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + "." + std::to_string(::getpid()) + "." + std::to_string(counter++) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text;
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        std::error_code rm;
        fs::remove(tmp, rm);
        return false;
    }
    return true;
}

HttpRequest get(const std::string& url, const std::shared_ptr<std::atomic<bool>>& cancel, size_t maxBytes) {
    HttpRequest req;
    req.url = url;
    req.headers = {{"Accept", "application/vnd.github+json"}, {"User-Agent", "zotero-for-kindle/" + appVersion().str()}};
    req.timeoutS = 30;
    req.maxBodyBytes = maxBytes;
    req.cancel = cancel;
    return req;
}

struct Asset {
    std::string url;
    int64_t size = 0;
};

// The named assets of a GitHub release JSON; nullopt if it isn't a release.
std::optional<std::pair<std::string, std::map<std::string, Asset>>> releaseAssets(const std::string& body) {
    const auto j = json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("tag_name") || !j["tag_name"].is_string()) return std::nullopt;
    std::map<std::string, Asset> assets;
    if (j.contains("assets") && j["assets"].is_array())
        for (const auto& a : j["assets"]) {
            if (!a.is_object() || !a.contains("name") || !a["name"].is_string() ||
                !a.contains("browser_download_url") || !a["browser_download_url"].is_string())
                continue;
            Asset x{a["browser_download_url"].get<std::string>()};
            if (a.contains("size") && a["size"].is_number_integer()) x.size = a["size"].get<int64_t>();
            assets[a["name"].get<std::string>()] = x;
        }
    return std::make_pair(j["tag_name"].get<std::string>(), std::move(assets));
}

bool cancelled(const std::shared_ptr<std::atomic<bool>>& c) { return c && *c; }

constexpr int64_t kStampSlackMs = 24LL * 3600 * 1000;

// A registry's "updated" as tools/registry.sh stamps it (YYYY-MM-DDTHH:MM:SSZ, UTC), in ms since
// the epoch; nullopt for anything else.
std::optional<int64_t> stampMs(const std::string& s) {
    if (s.size() != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s[19] != 'Z')
        return std::nullopt;
    for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18})
        if (s[i] < '0' || s[i] > '9') return std::nullopt;
    std::tm tm{};
    tm.tm_year = std::stoi(s.substr(0, 4)) - 1900;
    tm.tm_mon = std::stoi(s.substr(5, 2)) - 1;
    tm.tm_mday = std::stoi(s.substr(8, 2));
    tm.tm_hour = std::stoi(s.substr(11, 2));
    tm.tm_min = std::stoi(s.substr(14, 2));
    tm.tm_sec = std::stoi(s.substr(17, 2));
    if (tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour > 23 || tm.tm_min > 59 || tm.tm_sec > 60)
        return std::nullopt;
    return static_cast<int64_t>(::timegm(&tm)) * 1000;
}

CheckResult failure(const HttpResponse& r) {
    if (r.curlCode != 0) return {CheckStatus::Offline, "Couldn't reach GitHub: " + r.curlError};
    if (r.status == 403 || r.status == 429) return {CheckStatus::Failed, "GitHub is busy. Try again in an hour."};
    return {CheckStatus::Failed, "GitHub answered HTTP " + std::to_string(r.status) + "."};
}

}  // namespace

std::string cacheDir(const std::string& pluginsDir) { return (fs::path(pluginsDir) / ".catalog").string(); }

Cache loadCache(const std::string& pluginsDir, const std::array<uint8_t, 32>* registryKey) {
    Cache c;
    const fs::path dir = cacheDir(pluginsDir);
    if (auto text = readFile(dir / "registry.json")) {
        const auto sig = registryKey ? readFile(dir / "registry.json.sig") : std::nullopt;
        if (!registryKey || (sig && verifySignature(*text, *sig, *registryKey))) c.registry = parseRegistry(*text, nullptr);
    }
    if (auto text = readFile(dir / "latest.json")) {
        const auto j = json::parse(*text, nullptr, false);
        try {
            if (j.is_object()) {
                c.registryMs = j.value("registryMs", int64_t{0});
                if (j.contains("plugins") && j["plugins"].is_object())
                    for (const auto& [id, p] : j["plugins"].items()) {
                        auto v = parseVersion(p.at("version").get<std::string>());
                        if (!v) continue;
                        c.latest[id] = {*v, p.at("zipUrl").get<std::string>(), p.at("sigUrl").get<std::string>(),
                                        p.at("zipSize").get<int64_t>(), p.at("checkedMs").get<int64_t>()};
                    }
            }
        } catch (const json::exception&) {
            c.registryMs = 0;
            c.latest.clear();
        }
    }
    if (auto text = readFile(dir / "installed.json")) {
        const auto j = json::parse(*text, nullptr, false);
        if (j.is_object())
            for (const auto& [id, v] : j.items())
                if (v.is_string() && v.get<std::string>() == "catalog") c.fromCatalog.insert(id);
    }
    return c;
}

bool saveCache(const std::string& pluginsDir, const Cache& c) {
    const fs::path dir = cacheDir(pluginsDir);
    json plugins = json::object();
    for (const auto& [id, l] : c.latest)
        plugins[id] = {{"version", l.version.str()}, {"zipUrl", l.zipUrl}, {"sigUrl", l.sigUrl},
                       {"zipSize", l.zipSize}, {"checkedMs", l.checkedMs}};
    json installed = json::object();
    for (const auto& id : c.fromCatalog) installed[id] = "catalog";
    const auto dump = [](const json& j) { return j.dump(1, ' ', false, json::error_handler_t::replace); };
    const bool a = writeAtomic(dir / "latest.json", dump({{"registryMs", c.registryMs}, {"plugins", plugins}}));
    const bool b = writeAtomic(dir / "installed.json", dump(installed));
    return a && b;
}

const Entry* find(const Cache& c, std::string_view id) {
    if (!c.registry) return nullptr;
    for (const auto& e : c.registry->plugins)
        if (e.id == id) return &e;
    return nullptr;
}

std::optional<Latest> updateFor(const Cache& c, std::string_view id, std::string_view installedVersion) {
    auto it = c.latest.find(std::string(id));
    if (it == c.latest.end()) return std::nullopt;
    const auto installed = parseVersion(installedVersion);
    if (!installed || it->second.version <= *installed) return std::nullopt;
    return it->second;
}

std::optional<Latest> fetchLatest(Http& http, const Entry& e, int64_t nowMs, std::shared_ptr<std::atomic<bool>> cancel,
                                  std::string* error) {
    const HttpResponse r = http.send(get("https://api.github.com/repos/" + e.repo + "/releases/latest", cancel, kMaxRegistryBytes));
    if (r.curlCode != 0) {
        if (error) *error = "No Wi-Fi.";
        return std::nullopt;
    }
    if (r.status != 200) {
        if (error) *error = failure(r).message;
        return std::nullopt;
    }
    const auto pr = releaseAssets(r.body);
    if (!pr) {
        if (error) *error = "Couldn't read the plugin's latest release.";
        return std::nullopt;
    }
    const auto version = versionFromTag(pr->first);
    const auto zip = pr->second.find("plugin.zip"), zipSig = pr->second.find("plugin.zip.sig");
    if (!version || zip == pr->second.end() || zipSig == pr->second.end()) {
        if (error) *error = "The plugin's latest release is missing its package.";
        return std::nullopt;
    }
    return Latest{*version, zip->second.url, zipSig->second.url, zip->second.size, nowMs};
}

CheckResult runCheck(Http& http, const CheckOptions& opt, const std::string& pluginsDir,
                     const std::vector<std::string>& installedIds, bool force,
                     std::shared_ptr<std::atomic<bool>> cancel, const std::string& pageId) {
    const CheckResult stopped{CheckStatus::Failed, "Cancelled."};
    if (cancelled(cancel)) return stopped;

    // The registry: its release, then registry.json and its signature.
    const HttpResponse rel = http.send(get(opt.feed, cancel, kMaxRegistryBytes));
    if (cancelled(cancel)) return stopped;
    if (rel.curlCode == 0 && rel.status == 404) return {CheckStatus::NoCatalog, kNoPlugins};
    if (rel.curlCode != 0 || rel.status != 200) return failure(rel);
    const auto release = releaseAssets(rel.body);
    if (!release || !release->second.count("registry.json") || !release->second.count("registry.json.sig"))
        return {CheckStatus::Failed, "The catalog's release has no registry.json."};
    const HttpResponse sig = http.send(get(release->second.at("registry.json.sig").url, cancel, 4096));
    if (cancelled(cancel)) return stopped;
    if (sig.curlCode != 0 || sig.status != 200) return failure(sig);
    const HttpResponse body = http.send(get(release->second.at("registry.json").url, cancel, kMaxRegistryBytes));
    if (cancelled(cancel)) return stopped;
    if (body.curlCode != 0 || body.status != 200) return failure(body);
    if (!verifySignature(body.body, sig.body, opt.registryKey))
        return {CheckStatus::Failed, "The catalog isn't signed with the app's key."};
    std::string why;
    auto registry = parseRegistry(body.body, &why);
    if (!registry) return {CheckStatus::Failed, "The catalog couldn't be read: " + why};
    // An older registry is still validly signed: served again (a stale mirror, an attacker), it
    // would undo a revocation or a key change. Kept one changed on disk: no reference. A kept
    // stamp that isn't tools/registry.sh's form, or lies more than a day ahead of this Kindle's
    // clock, is no reference either: it would refuse every later registry.
    const Cache kept = loadCache(pluginsDir, &opt.registryKey);
    const auto keptAt = kept.registry ? stampMs(kept.registry->updated) : std::nullopt;
    if (keptAt && *keptAt <= opt.wallMs() + kStampSlackMs) {
        const auto newAt = stampMs(registry->updated);
        if (!newAt || *newAt < *keptAt) return {CheckStatus::Failed, "The catalog is older than the one this Kindle has."};
    }

    const fs::path dir = cacheDir(pluginsDir);
    if (!writeAtomic(dir / "registry.json.sig", sig.body) || !writeAtomic(dir / "registry.json", body.body))
        return {CheckStatus::Failed, "Couldn't save the catalog."};
    Cache cache = loadCache(pluginsDir);
    cache.registry = std::move(registry);
    cache.registryMs = opt.wallMs();

    // Each installed plugin in the registry, at most every 6 h (its page open: 1 h) unless forced.
    for (const auto& id : installedIds) {
        const Entry* e = find(cache, id);
        if (!e) continue;
        auto old = cache.latest.find(id);
        const int64_t now = opt.wallMs();
        if (!force && old != cache.latest.end() && now >= old->second.checkedMs &&
            now - old->second.checkedMs < (id == pageId ? kPageCheckEveryMs : kPluginCheckEveryMs))
            continue;
        if (cancelled(cancel)) break;
        if (auto l = fetchLatest(http, *e, now, cancel)) cache.latest[id] = *l;  // else quietly: tried again next time
    }
    if (!saveCache(pluginsDir, cache)) return {CheckStatus::Failed, "Couldn't save the catalog."};
    if (cancelled(cancel)) return stopped;
    return {CheckStatus::Ok, ""};
}

}  // namespace zk::catalog
