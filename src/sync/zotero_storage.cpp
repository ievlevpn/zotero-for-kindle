#include "sync/zotero_storage.h"

#include "core/free_space.h"
#include "sync/config.h"
#include "sync/snapshot_zip.h"
#include "sync/webdav.h"  // localFileName, md5OfFile

#include <utime.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include <nlohmann/json.hpp>

namespace zk {

namespace fs = std::filesystem;

namespace {

struct Cleanup {
    fs::path p;
    ~Cleanup() {
        std::error_code e;
        fs::remove_all(p, e);
    }
};

bool fail(UserError* err, UserError e) {
    if (err) *err = std::move(e);
    return false;
}

std::string urlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace

ZoteroStorage::ZoteroStorage(Http& http, int64_t userId, std::string apiKey)
    : http_(http), userId_(userId), apiKey_(std::move(apiKey)), freeSpace_(freeBytesAt) {}

bool ZoteroStorage::download(const AttachmentRecord& a, const std::string& destDir, UserError* err) {
    const std::string name = localFileName(a);
    // 1. Where the file is: Zotero answers with a redirect (the key stays with Zotero).
    HttpRequest where;
    // A group's file is in the group's storage: /groups/<id>/items/<key>/file.
    where.url = "https://api.zotero.org/" + (a.lib != kMyLibrary ? "groups/" + std::to_string(a.lib) : "users/" + std::to_string(userId_)) +
                "/items/" + a.key + "/file";
    where.headers = {{"Zotero-API-Key", apiKey_}, {"Zotero-API-Version", "3"}};
    where.followRedirects = false;
    where.timeoutS = 60;
    const HttpResponse r = rate_->send(http_, where, [&](const HttpResponse& busy) {
        if (onRateWait_) onRateWait_(classify(busy, NetState{}, "api.zotero.org", false));
    });
    if (r.curlCode == 0 && r.status == 404)
        return fail(err, {ErrorKind::NotOnServer, name + " isn't in Zotero storage. Sync it from your computer first.",
                          "HTTP 404"});
    if (r.curlCode == 0 && r.status == 403)
        return fail(err, {ErrorKind::ApiKeyRejected,
                          "This API key can't download files. Allow file access for it at zotero.org/settings/keys.",
                          "HTTP 403"});
    if (r.curlCode || r.status < 300 || r.status >= 400) {
        UserError e = classify(r, r.curlCode ? probeNetState() : NetState{}, "api.zotero.org", false);
        if (e.kind == ErrorKind::None) e = {ErrorKind::Other, "Zotero didn't send " + name + ".", "HTTP " + std::to_string(r.status)};
        return fail(err, e);
    }
    const auto location = r.headers.find("location");
    if (location == r.headers.end() || location->second.empty())
        return fail(err, {ErrorKind::Other, "Zotero didn't send " + name + ".", "redirect without a location"});

    // 2. The file itself, staged, then checked and moved into place.
    std::error_code ec;
    fs::create_directories(destDir, ec);
    const fs::path stage = fs::path(destDir) / ("." + a.key + ".part");
    Cleanup cleanup{stage};
    fs::create_directories(stage, ec);
    const fs::path staged = stage / name;
    HttpRequest get;
    get.url = location->second;
    get.outFile = staged.string();
    get.timeoutS = 0;
    get.stallSeconds = kFileStallSeconds;
    get.onProgress = progress_;
    const HttpResponse f = http_.send(get);
    if (f.curlCode == 23 /* CURLE_WRITE_ERROR */ && freeSpace_(destDir) < (1u << 20))
        return fail(err, {ErrorKind::DiskFull, "Not enough space for " + name + ".", "curl 23: " + f.curlError});
    if (f.curlCode || f.status != 200) {
        if (f.curlCode == 0 && (f.status == 401 || f.status == 403))
            return fail(err, {ErrorKind::Other, "Zotero storage refused the download for " + name + ".",
                              "HTTP " + std::to_string(f.status)});
        return fail(err, classify(f, f.curlCode ? probeNetState() : NetState{}, hostOf(get.url), false));
    }
    if (progress_) {
        const auto size = static_cast<int64_t>(fs::file_size(staged, ec));
        progress_(size, size);
    }
    // A file Zotero holds zipped (a web snapshot of several files, say): the zip comes, marked
    // Zotero-File-Compressed. A snapshot's page itself never starts as a zip does.
    const auto compressed = r.headers.find("zotero-file-compressed");
    if ((compressed != r.headers.end() && compressed->second == "Yes") || (isWebSnapshot(a.contentType) && startsAsZip(staged))) {
        const fs::path zip = fs::path(destDir) / ("." + a.key + ".zip.part");
        Cleanup zipCleanup{zip};
        fs::rename(staged, zip, ec);
        if (ec) return fail(err, {ErrorKind::Other, "Can't save " + name + ": " + ec.message() + ".", ec.message()});
        return installSnapshot(a, zip.string(), destDir, a.mtime, [&] { return freeSpace_(destDir); }, err);
    }
    const std::string md5 = md5OfFile(staged.string());
    if (md5.empty() || md5 != a.md5)
        return fail(err, {ErrorKind::Checksum,
                          name + " doesn't match Zotero's copy (checksum). Sync it again from your computer.",
                          "md5 " + md5 + " != " + a.md5});
    if (a.mtime > 0) {
        struct utimbuf t {};
        t.actime = t.modtime = static_cast<time_t>(a.mtime / 1000);
        ::utime(staged.c_str(), &t);
    }
    const fs::path finalDir = fs::path(destDir) / a.key;
    if (isWebSnapshot(a.contentType)) fs::remove_all(finalDir, ec);  // an older copy and its files
    fs::create_directories(finalDir, ec);
    fs::rename(staged, finalDir / name, ec);
    if (ec) return fail(err, {ErrorKind::Other, "Can't save " + name + ": " + ec.message() + ".", ec.message()});
    return true;
}

namespace {

int64_t parseVersionHeader(const HttpResponse& r) {
    auto it = r.headers.find("last-modified-version");
    if (it == r.headers.end()) return 0;
    try {
        return std::stoll(it->second);
    } catch (...) {
        return 0;
    }
}

}  // namespace

UploadOutcome ZoteroStorage::uploadFile(const AttachmentRecord& a, const std::string& localFilePath,
                                        const std::string& oldMd5, UserError* err) {
    UploadOutcome out;
    auto failOut = [&](UserError e) {
        fail(err, std::move(e));
        return out;
    };
    const std::string name = localFileName(a);
    std::ifstream in(localFilePath, std::ios::binary);
    if (!in) return failOut({ErrorKind::Other, "Can't read " + name + " for upload.", localFilePath});
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string md5 = md5OfFile(localFilePath);
    if (md5.empty()) return failOut({ErrorKind::Other, "Can't hash " + name + " for upload.", localFilePath});

    const std::string fileUrl =
        "https://api.zotero.org/" +
        (a.lib != kMyLibrary ? "groups/" + std::to_string(a.lib) : "users/" + std::to_string(userId_)) +
        "/items/" + a.key + "/file";

    auto makeApiReq = [&] {
        HttpRequest req;
        req.method = "POST";
        req.url = fileUrl;
        req.headers = {{"Zotero-API-Key", apiKey_},
                       {"Zotero-API-Version", "3"},
                       {"Content-Type", "application/x-www-form-urlencoded"}};
        if (oldMd5.empty()) req.headers.emplace_back("If-None-Match", "*");
        else req.headers.emplace_back("If-Match", oldMd5);
        req.timeoutS = 60;
        return req;
    };

    // Step 1: request upload authorization from Zotero API v3.
    HttpRequest auth = makeApiReq();
    auth.body = "md5=" + urlEncode(md5) + "&filename=" + urlEncode(name) +
                "&filesize=" + std::to_string(bytes.size()) + "&mtime=" + std::to_string(a.mtime);
    const HttpResponse r1 = rate_->send(http_, auth, [&](const HttpResponse& busy) {
        if (onRateWait_) onRateWait_(classify(busy, NetState{}, "api.zotero.org", false));
    });
    if (r1.curlCode == 0 && r1.status == 412) {
        out.preconditionFailed = true;
        return out;
    }
    if (r1.curlCode == 0 && r1.status == 403)
        return failOut({ErrorKind::ApiKeyRejected,
                        "This API key can't upload files. Allow file access at zotero.org/settings/keys.",
                        "HTTP 403"});
    if (r1.curlCode || r1.status != 200) {
        UserError e = classify(r1, r1.curlCode ? probeNetState() : NetState{}, "api.zotero.org", false, "POST");
        if (e.kind == ErrorKind::None)
            e = {ErrorKind::Other, "Zotero didn't authorize uploading " + name + ".", "HTTP " + std::to_string(r1.status)};
        return failOut(e);
    }
    const nlohmann::json j = nlohmann::json::parse(r1.body, nullptr, false);
    if (!j.is_object())
        return failOut({ErrorKind::Other, "Zotero returned invalid upload authorization for " + name + ".", "bad JSON"});
    if (j.value("exists", 0) == 1) {
        out.ok = true;
        out.newVersion = parseVersionHeader(r1);
        return out;  // Zotero already has identical content
    }

    const std::string uploadUrl = j.value("url", "");
    const std::string contentType = j.value("contentType", "");
    const std::string prefix = j.value("prefix", "");
    const std::string suffix = j.value("suffix", "");
    const std::string uploadKey = j.value("uploadKey", "");
    if (uploadUrl.empty() || uploadKey.empty())
        return failOut({ErrorKind::Other, "Zotero upload authorization is incomplete for " + name + ".", "missing url/uploadKey"});

    // Step 2: upload file bytes directly to the signed storage URL (no Zotero API key).
    if (onAuthorizeUrl_) onAuthorizeUrl_(uploadUrl);
    HttpRequest put;
    put.method = "POST";
    put.url = uploadUrl;
    if (!contentType.empty()) put.headers.emplace_back("Content-Type", contentType);
    put.body.reserve(prefix.size() + bytes.size() + suffix.size());
    put.body += prefix;
    put.body += bytes;
    put.body += suffix;
    put.timeoutS = 120;
    const HttpResponse r2 = http_.send(put);
    if (r2.curlCode || (r2.status != 200 && r2.status != 201 && r2.status != 204)) {
        UserError e = classify(r2, r2.curlCode ? probeNetState() : NetState{}, hostOf(uploadUrl), false, "POST");
        if (e.kind == ErrorKind::None)
            e = {ErrorKind::Other, "Zotero storage refused uploading " + name + ".", "HTTP " + std::to_string(r2.status)};
        return failOut(e);
    }

    // Step 3: register completed upload with Zotero API.
    HttpRequest reg = makeApiReq();
    reg.body = "upload=" + urlEncode(uploadKey);
    const HttpResponse r3 = rate_->send(http_, reg, [&](const HttpResponse& busy) {
        if (onRateWait_) onRateWait_(classify(busy, NetState{}, "api.zotero.org", false));
    });
    if (r3.curlCode == 0 && r3.status == 412) {
        out.preconditionFailed = true;
        return out;
    }
    if (r3.curlCode || (r3.status != 204 && r3.status != 200)) {
        UserError e = classify(r3, r3.curlCode ? probeNetState() : NetState{}, "api.zotero.org", false, "POST");
        if (e.kind == ErrorKind::None)
            e = {ErrorKind::Other, "Zotero didn't finish registering " + name + ".", "HTTP " + std::to_string(r3.status)};
        return failOut(e);
    }
    out.ok = true;
    out.newVersion = parseVersionHeader(r3);
    return out;
}

namespace {

// WebDAV for My Library's files, Zotero storage for groups' (Zotero never puts a group's files on
// the user's WebDAV).
class WebDavAndGroups final : public FileStore {
public:
    WebDavAndGroups(Http& http, const Config& c)
        : webdav_(http, c.webdavUrl, c.webdavUser, c.webdavPassword, WebDavTls{c.webdavCaBundle, c.webdavPinnedPubkey}),
          zotero_(http, c.userId, c.apiKey) {}
    bool download(const AttachmentRecord& a, const std::string& destDir, UserError* err) override {
        if (a.lib != kMyLibrary) return zotero_.download(a, destDir, err);
        return webdav_.download(a, destDir, err);
    }
    UploadOutcome uploadFile(const AttachmentRecord& a, const std::string& localFilePath, const std::string& oldMd5,
                             UserError* err) override {
        if (a.lib != kMyLibrary) return zotero_.uploadFile(a, localFilePath, oldMd5, err);
        return webdav_.uploadFile(a, localFilePath, oldMd5, err);
    }
    bool upload(const AttachmentRecord& a, const std::string& localFilePath, const std::string& oldMd5,
                UserError* err) override {
        return uploadFile(a, localFilePath, oldMd5, err).ok;
    }
    void setOnAuthorizeUploadUrl(std::function<void(const std::string&)> f) override {
        zotero_.setOnAuthorizeUploadUrl(std::move(f));
    }
    void setProgress(std::function<void(int64_t, int64_t)> f) override {
        webdav_.setProgress(f);
        zotero_.setProgress(std::move(f));
    }
    void setRateLimiter(RateLimiter& r) override { zotero_.setRateLimiter(r); }
    void setOnRateWait(std::function<void(const UserError&)> f) override { zotero_.setOnRateWait(std::move(f)); }

private:
    WebDav webdav_;
    ZoteroStorage zotero_;
};

}  // namespace

std::unique_ptr<FileStore> makeFileStore(Http& http, const Config& c) {
    if (!c.webdavUrl.empty()) return std::make_unique<WebDavAndGroups>(http, c);
    return std::make_unique<ZoteroStorage>(http, c.userId, c.apiKey);
}

}  // namespace zk
