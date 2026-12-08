#pragma once
// Zotero's own file storage, through the Web API: GET /users/<id>/items/<key>/file answers with
// a redirect to a short-lived storage link, which is fetched without the API key. The file comes
// as it is, or zipped when Zotero holds it so (a web snapshot with its files: unpacked whole, see
// installSnapshot); its MD5 is checked against the attachment's. Downloads only.

#include "net/http.h"
#include "sync/file_store.h"
#include "zotero/rate_limit.h"

#include <cstdint>
#include <functional>
#include <string>

namespace zk {

class ZoteroStorage final : public FileStore {
public:
    ZoteroStorage(Http&, int64_t userId, std::string apiKey);
    bool download(const AttachmentRecord&, const std::string& destDir, UserError*) override;
    UploadOutcome uploadFile(const AttachmentRecord&, const std::string& localFilePath, const std::string& oldMd5,
                             UserError*) override;
    bool upload(const AttachmentRecord& a, const std::string& localFilePath, const std::string& oldMd5,
                UserError* err) override {
        return uploadFile(a, localFilePath, oldMd5, err).ok;
    }
    void setOnAuthorizeUploadUrl(std::function<void(const std::string&)> f) override { onAuthorizeUrl_ = std::move(f); }
    void setProgress(std::function<void(int64_t done, int64_t total)> f) override { progress_ = std::move(f); }
    void setRateLimiter(RateLimiter& r) override { rate_ = &r; }
    void setOnRateWait(std::function<void(const UserError&)> f) override { onRateWait_ = std::move(f); }
    // Free bytes at a path (statvfs by default); tests inject their own.
    void setFreeSpaceProbe(std::function<uint64_t(const std::string& path)> f) { freeSpace_ = std::move(f); }

private:
    Http& http_;
    int64_t userId_;
    std::string apiKey_;
    std::function<uint64_t(const std::string&)> freeSpace_;
    std::function<void(int64_t, int64_t)> progress_;
    RateLimiter ownRate_;
    RateLimiter* rate_ = &ownRate_;  // for the /file requests to api.zotero.org (not the storage link)
    std::function<void(const UserError&)> onRateWait_;
    std::function<void(const std::string&)> onAuthorizeUrl_;
};

}  // namespace zk
