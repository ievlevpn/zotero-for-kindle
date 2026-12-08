#pragma once
// Where attachment files come from: the user's WebDAV server, or Zotero's own storage. The sync
// worker uses whichever the account is set up for (WebDAV when its address is set).

#include "net/errors.h"
#include "store/records.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace zk {

struct Config;
class Http;
class RateLimiter;

// A file's download has no limit on its whole time (a large book over a slow line takes long);
// it ends once it has stalled (under 1 KB/s) for this long.
constexpr int kFileStallSeconds = 60;

struct UploadOutcome {
    bool ok = false;
    bool preconditionFailed = false;     // Zotero Storage HTTP 412 (stale If-Match / If-None-Match)
    bool needsApiMetadataPatch = false;  // WebDAV: caller must PATCH md5+mtime on api.zotero.org
    int64_t newVersion = 0;              // Last-Modified-Version returned by Zotero Storage (if any)
};

class FileStore {
public:
    virtual ~FileStore() = default;
    // The file into destDir/<key>/<localFileName>, its MD5 checked against the attachment's.
    // On failure nothing is left behind.
    virtual bool download(const AttachmentRecord&, const std::string& destDir, UserError*) = 0;
    // Uploads a local file (Scribbles.pdf) to storage (WebDAV <key>.zip + <key>.prop, or Zotero
    // Storage 3-step API v3 upload). `oldMd5` is the previous synced MD5 (empty for first upload).
    virtual UploadOutcome uploadFile(const AttachmentRecord& a, const std::string& localFilePath,
                                     const std::string& oldMd5, UserError* err) {
        UploadOutcome out;
        out.ok = upload(a, localFilePath, oldMd5, err);
        return out;
    }
    virtual bool upload(const AttachmentRecord&, const std::string& /*localFilePath*/,
                        const std::string& /*oldMd5*/, UserError*) {
        return false;
    }
    // Optional callback invoked with an authorized single-use upload URL returned by Zotero API
    // step 1, so WriteGuard can permit the subsequent step-2 POST to that exact URL.
    virtual void setOnAuthorizeUploadUrl(std::function<void(const std::string&)>) {}
    // Called while the file downloads (bytes done, total; total 0 = unknown).
    virtual void setProgress(std::function<void(int64_t done, int64_t total)>) = 0;
    // Zotero's rate limits (zotero/rate_limit.h) for requests to Zotero: the limiter to share with
    // the API (one Backoff for both), and what to tell while one is waited out. WebDAV has none.
    virtual void setRateLimiter(RateLimiter&) {}
    virtual void setOnRateWait(std::function<void(const UserError&)>) {}
};

// WebDAV when the account has a WebDAV address, Zotero storage otherwise. A group's files always
// come from Zotero storage (/groups/<id>/items/<key>/file), WebDAV or not.
std::unique_ptr<FileStore> makeFileStore(Http&, const Config&);

}  // namespace zk
