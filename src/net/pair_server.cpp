#include "net/pair_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <random>

#include "core/log.h"
#include "monocypher.h"

namespace zk {

using nlohmann::json;

namespace {

constexpr const char* kAad = "zk-pair-v1";
constexpr int kMaxBadAttempts = 8;

void fillRandom(uint8_t* dst, size_t n) {
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t off = 0;
        while (off < n) {
            ssize_t r = ::read(fd, dst + off, n - off);
            if (r <= 0) break;
            off += static_cast<size_t>(r);
        }
        ::close(fd);
        if (off == n) return;
    }
    std::random_device rd;
    for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(rd() & 0xFF);
}

std::string base64UrlEncode(const uint8_t* data, size_t len) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t v = (a << 16) | (b << 8) | c;
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        if (i + 1 < len) out.push_back(kTab[(v >> 6) & 63]);
        if (i + 2 < len) out.push_back(kTab[v & 63]);
    }
    return out;
}

bool base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    out.clear();
    auto val = [](char ch) -> int {
        if (ch >= 'A' && ch <= 'Z') return ch - 'A';
        if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9') return ch - '0' + 52;
        if (ch == '+' || ch == '-') return 62;
        if (ch == '/' || ch == '_') return 63;
        return -1;
    };
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : in) {
        if (ch == '=' || std::isspace(static_cast<unsigned char>(ch))) continue;
        const int v = val(ch);
        if (v < 0) return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
        }
    }
    return true;
}

std::string hexEncode(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool hexDecode(const std::string& s, uint8_t* dst, size_t expectedBytes) {
    if (s.size() != expectedBytes * 2) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < expectedBytes; ++i) {
        const int hi = nib(s[i * 2]), lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        dst[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string htmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out.push_back(c);
    }
    return out;
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::string normalizeCode(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (c == '-' || std::isspace(static_cast<unsigned char>(c))) continue;
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return out;
}

bool sendAll(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t n = ::send(fd, data + off, len - off, flags);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

void sendHttp(int fd, int status, const char* contentType, const std::string& body) {
    const char* reason = status == 200 ? "OK" : status == 400 ? "Bad Request" : status == 403 ? "Forbidden" : "Not Found";
    char hdr[512];
    int n = std::snprintf(
        hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n\r\n",
        status, reason, contentType, body.size());
    if (n > 0) sendAll(fd, hdr, static_cast<size_t>(n));
    if (!body.empty()) sendAll(fd, body.data(), body.size());
}

}  // namespace

std::string detectLanIp() {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0 || !list) return {};
    std::string preferred, fallback;
    for (ifaddrs* ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        char buf[INET_ADDRSTRLEN] = {};
        const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        if (!::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) continue;
        const std::string ip(buf);
        const std::string name(ifa->ifa_name ? ifa->ifa_name : "");
        // Ignore link-local 169.254.x.x and Kindle USBNet 192.168.15.x unless nothing else exists
        if (ip.rfind("169.254.", 0) == 0) continue;
        if (name == "wlan0" || name == "en0") {
            preferred = ip;
            break;
        }
        if (fallback.empty() && name != "usb0" && name.rfind("utun", 0) != 0) fallback = ip;
    }
    ::freeifaddrs(list);
    return !preferred.empty() ? preferred : fallback;
}

PairServer::~PairServer() { stop(); }

bool PairServer::start(Options opts, Checker checker, std::function<void()> onPaired) {
    stop();
    opts_ = std::move(opts);
    checker_ = std::move(checker);
    onPaired_ = std::move(onPaired);

    host_ = opts_.bindHost.empty() ? detectLanIp() : opts_.bindHost;
    if (host_.empty()) return false;

    fillRandom(qrSecret_, sizeof qrSecret_);
    fillRandom(salt_, sizeof salt_);
    qrSecretB64_ = base64UrlEncode(qrSecret_, sizeof qrSecret_);

    // 6-char unambiguous code for laptop typing (32-symbol alphabet)
    static constexpr char kAlpha[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    uint8_t codeRand[6]{};
    fillRandom(codeRand, sizeof codeRand);
    code_.resize(6);
    for (int i = 0; i < 6; ++i) code_[i] = kAlpha[codeRand[i] & 31];

    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) return false;
    int one = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    auto tryBind = [&](uint16_t p) -> bool {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(p);
        if (host_ == "127.0.0.1") addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        else addr.sin_addr.s_addr = htonl(INADDR_ANY);
        return ::bind(listenFd_, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0;
    };
    if (!tryBind(opts_.preferredPort) && !tryBind(0)) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof bound;
    if (::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    port_ = ntohs(bound.sin_port);
    if (::listen(listenFd_, 8) != 0) {
        ::close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    ::fcntl(listenFd_, F_SETFL, O_NONBLOCK);
    if (::pipe(wakePipe_) == 0) {
        ::fcntl(wakePipe_[0], F_SETFL, O_NONBLOCK);
        ::fcntl(wakePipe_[1], F_SETFL, O_NONBLOCK);
    }

    if (opts_.manageFirewall && host_ != "127.0.0.1") openFirewall(port_);

    {
        std::lock_guard<std::mutex> lk(mu_);
        badAttempts_ = 0;
        result_.reset();
    }
    stopFlag_.store(false);
    running_.store(true);
    thread_ = std::thread(&PairServer::serveLoop, this);
    log(LogLevel::Info, "pair: listening on %s:%u", host_.c_str(), static_cast<unsigned>(port_));
    return true;
}

void PairServer::stop() {
    stopFlag_.store(true);
    if (wakePipe_[1] >= 0) {
        const uint8_t b = 1;
        ssize_t n = ::write(wakePipe_[1], &b, 1);
        (void)n;
    }
    if (thread_.joinable()) thread_.join();
    running_.store(false);
    if (listenFd_ >= 0) {
        ::close(listenFd_);
        listenFd_ = -1;
    }
    for (int i = 0; i < 2; ++i) {
        if (wakePipe_[i] >= 0) {
            ::close(wakePipe_[i]);
            wakePipe_[i] = -1;
        }
    }
    if (firewallOpened_) {
        closeFirewall(port_);
        firewallOpened_ = false;
    }
    crypto_wipe(qrSecret_, sizeof qrSecret_);
    crypto_wipe(salt_, sizeof salt_);
    port_ = 0;
}

std::string PairServer::baseUrl() const {
    if (host_.empty() || port_ == 0) return {};
    return "http://" + host_ + ":" + std::to_string(port_);
}

std::string PairServer::qrUrl() const {
    const std::string base = baseUrl();
    if (base.empty() || qrSecretB64_.empty()) return {};
    return base + "/#" + qrSecretB64_;
}

std::string PairServer::displayCode() const {
    if (code_.size() != 6) return code_;
    return code_.substr(0, 3) + "-" + code_.substr(3, 3);
}

std::optional<PairResult> PairServer::takeResult() {
    std::lock_guard<std::mutex> lk(mu_);
    auto out = std::move(result_);
    result_.reset();
    return out;
}

void PairServer::openFirewall(uint16_t port) {
#ifdef ZK_KINDLE
    char cmd[192];
    std::snprintf(cmd, sizeof cmd,
                  "iptables -I INPUT 1 -i wlan0 -p tcp --dport %u -j ACCEPT >/dev/null 2>&1",
                  static_cast<unsigned>(port));
    if (std::system(cmd) == 0) {
        firewallOpened_ = true;
        std::ofstream f("/tmp/zk-pair-port");
        if (f) f << port << "\n";
    }
#else
    (void)port;
#endif
}

void PairServer::closeFirewall(uint16_t port) {
#ifdef ZK_KINDLE
    char cmd[192];
    std::snprintf(cmd, sizeof cmd,
                  "iptables -D INPUT -i wlan0 -p tcp --dport %u -j ACCEPT >/dev/null 2>&1",
                  static_cast<unsigned>(port));
    int rc = std::system(cmd);
    (void)rc;
    ::unlink("/tmp/zk-pair-port");
#else
    (void)port;
#endif
}

void PairServer::deriveKey(bool qrMode, const std::string& codeInput, uint8_t keyOut[32]) const {
    if (qrMode) {
        std::memcpy(keyOut, qrSecret_, 16);
        std::memcpy(keyOut + 16, salt_, 16);
    } else {
        std::memset(keyOut, 0, 32);
        const std::string norm = normalizeCode(codeInput);
        const size_t n = std::min<size_t>(norm.size(), 6);
        std::memcpy(keyOut, norm.data(), n);
        std::memcpy(keyOut + 6, salt_, 26);
    }
}

bool PairServer::decryptPayload(const uint8_t key[32], const uint8_t nonce[12], const uint8_t tag[16],
                                const std::vector<uint8_t>& ciphertext, std::string& plaintextOut) {
    std::vector<uint8_t> plain(ciphertext.size());
    crypto_aead_ctx ctx{};
    crypto_aead_init_ietf(&ctx, key, nonce);
    const int rc = crypto_aead_read(&ctx, plain.data(), tag, reinterpret_cast<const uint8_t*>(kAad),
                                    std::strlen(kAad), ciphertext.data(), ciphertext.size());
    crypto_wipe(&ctx, sizeof ctx);
    if (rc != 0) return false;
    plaintextOut.assign(reinterpret_cast<const char*>(plain.data()), plain.size());
    crypto_wipe(plain.data(), plain.size());
    return true;
}

void PairServer::serveLoop() {
    while (!stopFlag_.load()) {
        pollfd pfds[2]{};
        pfds[0].fd = listenFd_;
        pfds[0].events = POLLIN;
        pfds[1].fd = wakePipe_[0];
        pfds[1].events = POLLIN;
        const nfds_t nfds = wakePipe_[0] >= 0 ? 2 : 1;
        const int pr = ::poll(pfds, nfds, 500);
        if (pr <= 0 || stopFlag_.load()) continue;
        if (pfds[0].revents & POLLIN) {
            for (;;) {
                int cfd = ::accept(listenFd_, nullptr, nullptr);
                if (cfd < 0) break;
                handleClient(cfd);
                ::close(cfd);
                if (stopFlag_.load()) break;
            }
        }
    }
}

void PairServer::handleClient(int cfd) {
    timeval tv{4, 0};
    ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    std::string req;
    req.reserve(4096);
    char buf[2048];
    size_t hdrEnd = std::string::npos;
    size_t contentLen = 0;
    while (req.size() < 32768) {
        ssize_t n = ::recv(cfd, buf, sizeof buf, 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
        if (hdrEnd == std::string::npos) {
            hdrEnd = req.find("\r\n\r\n");
            if (hdrEnd != std::string::npos) {
                std::string hdrs = req.substr(0, hdrEnd);
                std::string lower = hdrs;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                size_t cl = lower.find("content-length:");
                if (cl != std::string::npos) contentLen = static_cast<size_t>(std::strtoull(lower.c_str() + cl + 15, nullptr, 10));
                if (contentLen > 16384) {
                    sendHttp(cfd, 400, "application/json", R"({"ok":false,"error":"Payload too large"})");
                    return;
                }
            }
        }
        if (hdrEnd != std::string::npos && req.size() >= hdrEnd + 4 + contentLen) break;
    }
    if (hdrEnd == std::string::npos) return;

    const size_t eol = req.find("\r\n");
    const std::string line = req.substr(0, eol);
    const size_t sp1 = line.find(' ');
    const size_t sp2 = sp1 == std::string::npos ? std::string::npos : line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return;
    const std::string method = line.substr(0, sp1);
    const std::string path = line.substr(sp1 + 1, sp2 - sp1 - 1);

    if (method == "GET" && (path == "/" || path.rfind("/?", 0) == 0)) {
        sendHttp(cfd, 200, "text/html; charset=utf-8", buildHtmlPage());
        return;
    }
    if (method == "POST" && path == "/submit") {
        const std::string body = req.substr(hdrEnd + 4, contentLen);
        int status = 200;
        const std::string resp = handleSubmit(body, status);
        sendHttp(cfd, status, "application/json; charset=utf-8", resp);
        return;
    }
    sendHttp(cfd, 404, "text/plain", "Not found");
}

std::string PairServer::handleSubmit(const std::string& body, int& statusOut) {
    auto j = json::parse(body, nullptr, false);
    if (!j.is_object()) {
        statusOut = 400;
        return R"({"ok":false,"error":"Invalid request."})";
    }
    const std::string mode = j.value("mode", std::string{});
    const std::string nonceHex = j.value("nonce", std::string{});
    const std::string tagHex = j.value("tag", std::string{});
    const std::string ctB64 = j.value("ct", std::string{});
    const bool qrMode = (mode == "qr");
    if (!qrMode && mode != "code") {
        statusOut = 400;
        return R"({"ok":false,"error":"Invalid pairing mode."})";
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (result_.has_value()) {
            statusOut = 403;
            return R"({"ok":false,"error":"This Kindle is already paired."})";
        }
        if (badAttempts_ >= kMaxBadAttempts) {
            statusOut = 403;
            return R"({"ok":false,"error":"Too many wrong codes. Reopen Setup on your Kindle."})";
        }
    }

    uint8_t nonce[12]{}, tag[16]{};
    std::vector<uint8_t> ct;
    if (!hexDecode(nonceHex, nonce, 12) || !hexDecode(tagHex, tag, 16) || !base64Decode(ctB64, ct) || ct.empty()) {
        statusOut = 400;
        return R"({"ok":false,"error":"Malformed encrypted payload."})";
    }

    uint8_t key[32]{};
    deriveKey(qrMode, code_, key);
    std::string plain;
    const bool okDec = decryptPayload(key, nonce, tag, ct, plain);
    crypto_wipe(key, sizeof key);
    if (!okDec) {
        std::lock_guard<std::mutex> lk(mu_);
        ++badAttempts_;
        statusOut = 403;
        return qrMode ? R"({"ok":false,"error":"Pairing link expired. Scan the QR code on your Kindle again."})"
                      : R"({"ok":false,"error":"Wrong pairing code. Check the 6-character code on your Kindle."})";
    }

    auto pj = json::parse(plain, nullptr, false);
    crypto_wipe(plain.data(), plain.size());
    if (!pj.is_object()) {
        statusOut = 400;
        return R"({"ok":false,"error":"Invalid credentials format."})";
    }

    Config cfg;
    cfg.apiKey = trim(pj.value("apiKey", std::string{}));
    cfg.webdavUrl = trim(pj.value("webdavUrl", std::string{}));
    cfg.webdavUser = trim(pj.value("webdavUser", std::string{}));
    cfg.webdavPassword = pj.value("webdavPassword", std::string{});
    if (!cfg.webdavUrl.empty()) {
        cfg.webdavCaBundle = trim(pj.value("webdavCaBundle", std::string{}));
        cfg.webdavPinnedPubkey = trim(pj.value("webdavPinnedPubkey", std::string{}));
    }
    if (cfg.apiKey.empty()) {
        statusOut = 400;
        return R"({"ok":false,"error":"Paste your Zotero API key first."})";
    }

    std::string accountName;
    if (checker_) {
        const UserError err = checker_(cfg, &accountName);
        if (err.kind != ErrorKind::None) {
            statusOut = 400;
            json resp = {{"ok", false}, {"error", err.message}};
            return resp.dump();
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        result_ = PairResult{cfg, accountName};
    }
    if (onPaired_) onPaired_();
    statusOut = 200;
    json resp = {{"ok", true}, {"name", accountName}};
    return resp.dump();
}

std::string PairServer::buildHtmlPage() const {
    const std::string title = htmlEscape(opts_.title.empty() ? "Set up Zotero" : opts_.title);
    const std::string sub = htmlEscape(
        opts_.subtitle.empty() ? "Your credentials are encrypted with your Kindle's pairing key before leaving this browser."
                               : opts_.subtitle);
    const std::string saltHex = hexEncode(salt_, sizeof salt_);

    std::string html;
    html.reserve(8192);
    html += R"(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>)";
    html += title;
    html += R"( — Zotero for Kindle</title>
<style>
*{box-sizing:border-box}
body{margin:0;padding:24px 16px 40px;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:#f6f5f2;color:#1b1b18;line-height:1.45}
main{max-width:440px;margin:0 auto}
h1{font-family:Georgia,serif;font-size:26px;font-weight:700;margin:0 0 6px}
.sub{color:#5a5852;font-size:14px;margin:0 0 22px}
.card{background:#fff;border:1px solid #e2dfd8;border-radius:14px;padding:18px;margin-bottom:14px}
.step{font-size:11px;font-weight:700;letter-spacing:.06em;text-transform:uppercase;color:#6c6a63;margin-bottom:6px}
.card h2{font-size:16px;margin:0 0 8px}
.card p{font-size:13.5px;color:#52504a;margin:0 0 12px}
.btn-link{display:block;text-align:center;text-decoration:none;background:#1b1b18;color:#fff;padding:12px 16px;border-radius:10px;font-weight:600;font-size:15px}
.btn-link:hover{background:#33332e}
label{display:block;font-size:13px;font-weight:600;color:#3d3c37;margin:10px 0 5px}
input{width:100%;padding:11px 12px;border:1.5px solid #cfccc4;border-radius:10px;font-size:15px;font-family:inherit;background:#fff;color:#1b1b18}
input:focus{outline:none;border-color:#1b1b18}
input.mono{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;letter-spacing:.04em}
details{margin-top:12px;border-top:1px solid #eceae4;padding-top:12px}
summary{cursor:pointer;font-size:14px;font-weight:600;color:#3d3c37;user-select:none}
button.primary{width:100%;margin-top:16px;padding:13px 16px;border:none;border-radius:10px;background:#1b1b18;color:#fff;font-size:16px;font-weight:600;cursor:pointer}
button.primary:disabled{opacity:.5;cursor:default}
.badge{display:inline-block;font-size:12px;font-weight:600;color:#166534;background:#e8f5ec;border:1px solid #bbf0c9;padding:4px 10px;border-radius:999px;margin-bottom:12px}
.msg{margin-top:14px;padding:12px 14px;border-radius:10px;font-size:14px;display:none}
.msg.err{display:block;background:#fef2f2;border:1px solid #fecaca;color:#991b1b}
.msg.ok{display:block;background:#ecfdf5;border:1px solid #a7f3d0;color:#065f46;font-weight:600}
.note{font-size:12px;color:#78756e;text-align:center;margin-top:14px}
</style></head><body><main>
<h1>)";
    html += title;
    html += R"(</h1><p class="sub">)";
    html += sub;
    html += R"(</p>
<div class="card">
  <div class="step">Step 1</div>
  <h2>Create a Zotero API key</h2>
  <p>Opens Zotero with <b>library</b> and <b>write</b> access pre-selected. Tap <b>Save Key</b> at the bottom and copy the key.</p>
  <a class="btn-link" href="https://www.zotero.org/settings/keys/new?name=Kindle&amp;library_access=1&amp;write_access=1" target="_blank" rel="noopener">Create Zotero API Key &#8599;</a>
</div>
<form class="card" id="f">
  <div class="step">Step 2</div>
  <div id="qr-badge" class="badge" style="display:none">&#10003; Paired via QR code</div>
  <div id="code-wrap">
    <label for="code">Pairing code shown on your Kindle</label>
    <input id="code" class="mono" placeholder="XXX-XXX" autocomplete="off" autocapitalize="characters" spellcheck="false" maxlength="9">
  </div>
  <label for="key">Zotero API key</label>
  <input id="key" class="mono" placeholder="Paste your 24-character key" autocomplete="off" autocapitalize="off" spellcheck="false" required>
  <details id="dav">
    <summary>Using WebDAV for PDFs? (optional)</summary>
    <label for="durl">WebDAV URL</label>
    <input id="durl" type="url" placeholder="https://dav.example.com/zotero/">
    <label for="duser">WebDAV user</label>
    <input id="duser" autocomplete="username">
    <label for="dpass">WebDAV password</label>
    <input id="dpass" type="password" autocomplete="current-password">
    <details id="dav-tls">
      <summary>Custom TLS / IP-direct WebDAV (optional)</summary>
      <label for="dca">Custom CA bundle path on Kindle</label>
      <input id="dca" class="mono" placeholder="/mnt/us/zotero/webdav-ca.pem" autocomplete="off" spellcheck="false">
      <label for="dpin">Pinned public key</label>
      <input id="dpin" class="mono" placeholder="sha256//..." autocomplete="off" spellcheck="false">
    </details>
  </details>
  <button class="primary" id="btn" type="submit">Connect Kindle</button>
  <div id="msg" class="msg"></div>
</form>
<p class="note">Runs directly on your Kindle over local Wi-Fi. No cloud server involved.</p>
</main>
<script>
const SALT_HEX=")";
    html += saltHex;
    html += R"(";
const AAD=new TextEncoder().encode("zk-pair-v1");
function hexToBytes(h){const a=new Uint8Array(h.length/2);for(let i=0;i<a.length;i++)a[i]=parseInt(h.substr(i*2,2),16);return a}
function bytesToHex(b){return Array.from(b,x=>x.toString(16).padStart(2,"0")).join("")}
function b64UrlToBytes(s){s=s.replace(/-/g,"+").replace(/_/g,"/");while(s.length%4)s+="=";const r=atob(s);const o=new Uint8Array(r.length);for(let i=0;i<r.length;i++)o[i]=r.charCodeAt(i);return o}
function bytesToB64(b){let s="";for(let i=0;i<b.length;i++)s+=String.fromCharCode(b[i]);return btoa(s)}
function rotl(v,n){return((v<<n)|(v>>>(32-n)))>>>0}
function qr(s,a,b,c,d){
  s[a]=(s[a]+s[b])>>>0;s[d]=rotl(s[d]^s[a],16);
  s[c]=(s[c]+s[d])>>>0;s[b]=rotl(s[b]^s[c],12);
  s[a]=(s[a]+s[b])>>>0;s[d]=rotl(s[d]^s[a],8);
  s[c]=(s[c]+s[d])>>>0;s[b]=rotl(s[b]^s[c],7);
}
function chachaBlock(key,ctr,nonce){
  const dv=new DataView(key.buffer,key.byteOffset,32),nd=new DataView(nonce.buffer,nonce.byteOffset,12);
  const init=new Uint32Array([0x61707865,0x3320646e,0x79622d32,0x6b206574,
    dv.getUint32(0,true),dv.getUint32(4,true),dv.getUint32(8,true),dv.getUint32(12,true),
    dv.getUint32(16,true),dv.getUint32(20,true),dv.getUint32(24,true),dv.getUint32(28,true),
    ctr>>>0,nd.getUint32(0,true),nd.getUint32(4,true),nd.getUint32(8,true)]);
  const w=new Uint32Array(init);
  for(let i=0;i<10;i++){
    qr(w,0,4,8,12);qr(w,1,5,9,13);qr(w,2,6,10,14);qr(w,3,7,11,15);
    qr(w,0,5,10,15);qr(w,1,6,11,12);qr(w,2,7,8,13);qr(w,3,4,9,14);
  }
  const out=new Uint8Array(64),od=new DataView(out.buffer);
  for(let i=0;i<16;i++)od.setUint32(i*4,(w[i]+init[i])>>>0,true);
  return out;
}
function leBigInt(b,off,len){let v=0n;for(let i=len-1;i>=0;i--)v=(v<<8n)|BigInt(b[off+i]);return v}
function poly1305(otk,msg){
  const P=(1n<<130n)-5n;
  let r=leBigInt(otk,0,16)&0x0ffffffc0ffffffc0ffffffc0fffffffn;
  let s=leBigInt(otk,16,16),a=0n;
  for(let off=0;off<msg.length;off+=16){
    const n=Math.min(16,msg.length-off);
    let blk=leBigInt(msg,off,n)|(1n<<BigInt(n*8));
    a=((a+blk)*r)%P;
  }
  a=(a+s)&((1n<<128n)-1n);
  const tag=new Uint8Array(16);
  for(let i=0;i<16;i++){tag[i]=Number(a&0xffn);a>>=8n}
  return tag;
}
function aeadEncrypt(key,nonce,aad,pt){
  const otk=chachaBlock(key,0,nonce).subarray(0,32);
  const ct=new Uint8Array(pt.length);
  for(let off=0,ctr=1;off<pt.length;off+=64,ctr++){
    const ks=chachaBlock(key,ctr,nonce);
    const n=Math.min(64,pt.length-off);
    for(let i=0;i<n;i++)ct[off+i]=pt[off+i]^ks[i];
  }
  const pad16=n=>(16-(n%16))%16;
  const macData=new Uint8Array(aad.length+pad16(aad.length)+ct.length+pad16(ct.length)+16);
  let p=0;
  macData.set(aad,p);p+=aad.length+pad16(aad.length);
  macData.set(ct,p);p+=ct.length+pad16(ct.length);
  const dv=new DataView(macData.buffer);
  dv.setUint32(p,aad.length,true);dv.setUint32(p+4,0,true);
  dv.setUint32(p+8,ct.length,true);dv.setUint32(p+12,0,true);
  return{ct,tag:poly1305(otk,macData)};
}
const salt=hexToBytes(SALT_HEX);
let qrKey=null;
try{
  const h=location.hash.replace(/^#/,"").trim();
  if(h.length>=20){const b=b64UrlToBytes(h);if(b.length===16)qrKey=b;}
}catch{}
if(qrKey){
  document.getElementById("qr-badge").style.display="inline-block";
  document.getElementById("code-wrap").style.display="none";
}
const msgEl=document.getElementById("msg"),btn=document.getElementById("btn");
function showMsg(t,ok){msgEl.textContent=t;msgEl.className="msg "+(ok?"ok":"err")}
document.getElementById("f").addEventListener("submit",async e=>{
  e.preventDefault();
  const apiKey=document.getElementById("key").value.trim();
  if(!apiKey){showMsg("Paste your Zotero API key first.",false);return}
  const key32=new Uint8Array(32);
  let mode="qr";
  if(qrKey){
    key32.set(qrKey,0);key32.set(salt.subarray(0,16),16);
  }else{
    mode="code";
    const code=document.getElementById("code").value.replace(/[\s-]/g,"").toUpperCase();
    if(code.length!==6){showMsg("Enter the 6-character pairing code shown on your Kindle.",false);return}
    const cb=new TextEncoder().encode(code);
    key32.set(cb.subarray(0,6),0);key32.set(salt.subarray(0,26),6);
  }
  const payload=JSON.stringify({
    apiKey,
    webdavUrl:document.getElementById("durl").value.trim(),
    webdavUser:document.getElementById("duser").value.trim(),
    webdavPassword:document.getElementById("dpass").value,
    webdavCaBundle:document.getElementById("dca").value.trim(),
    webdavPinnedPubkey:document.getElementById("dpin").value.trim()
  });
  const nonce=new Uint8Array(12);
  crypto.getRandomValues(nonce);
  const{ct,tag}=aeadEncrypt(key32,nonce,AAD,new TextEncoder().encode(payload));
  btn.disabled=true;btn.textContent="Checking with Zotero…";msgEl.className="msg";
  try{
    const r=await fetch("/submit",{method:"POST",headers:{"Content-Type":"application/json"},
      body:JSON.stringify({mode,nonce:bytesToHex(nonce),tag:bytesToHex(tag),ct:bytesToB64(ct)})});
    const d=await r.json();
    if(d.ok){
      showMsg("Connected"+(d.name?" as "+d.name:"")+"! Your Kindle is syncing — you can close this page.",true);
      btn.textContent="Connected";
    }else{
      showMsg(d.error||"Could not connect.",false);
      btn.disabled=false;btn.textContent="Connect Kindle";
    }
  }catch{
    showMsg("Could not reach your Kindle. Check that both devices are on the same Wi-Fi.",false);
    btn.disabled=false;btn.textContent="Connect Kindle";
  }
});
</script></body></html>)";
    return html;
}

}  // namespace zk
