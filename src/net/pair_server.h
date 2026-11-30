#pragma once
// Temporary local Wi-Fi HTTP pairing server used exclusively while SetupScreen is open.
// Lets a user sign in from their phone (QR scan) or computer (short URL + 6-char code)
// without typing an API key on e-ink, without Tailscale, and without any cloud relay.
// Submitted credentials are encrypted end-to-end in the browser with RFC 8439 ChaCha20-Poly1305
// (decrypted with Monocypher) using either the QR URL fragment secret or the 6-char code.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "net/errors.h"
#include "sync/config.h"

namespace zk {

// Returns the device's local Wi-Fi IPv4 address (prefers wlan0 on Kindle, en0/en1 on macOS),
// or empty string when offline.
std::string detectLanIp();

struct PairResult {
    Config config;
    std::string accountName;
};

class PairServer {
public:
    // Validates `cfg` against Zotero/WebDAV (may populate cfg.userId and *nameOut).
    using Checker = std::function<UserError(Config& cfg, std::string* nameOut)>;

    struct Options {
        std::string title = "Set up Zotero";
        std::string subtitle;
        std::string bindHost;  // empty: detectLanIp(); set "127.0.0.1" for tests
        uint16_t preferredPort = 8473;
        bool manageFirewall = true;  // opens/closes single wlan0 iptables port on Kindle
    };

    PairServer() = default;
    ~PairServer();

    PairServer(const PairServer&) = delete;
    PairServer& operator=(const PairServer&) = delete;

    bool start(Options opts, Checker checker, std::function<void()> onPaired);
    void stop();

    bool running() const { return running_.load(); }
    uint16_t port() const { return port_; }
    const std::string& host() const { return host_; }
    std::string baseUrl() const;       // e.g. "http://192.168.1.42:8473" (for typing on a computer)
    std::string qrUrl() const;         // e.g. "http://192.168.1.42:8473/#<22-char-secret>"
    std::string displayCode() const;   // e.g. "K7X-9M2" (for computer pairing)

    std::optional<PairResult> takeResult();

    // Exposed for unit tests: RFC 8439 ChaCha20-Poly1305 unlock & key derivation.
    static bool decryptPayload(const uint8_t key[32], const uint8_t nonce[12], const uint8_t tag[16],
                               const std::vector<uint8_t>& ciphertext, std::string& plaintextOut);

private:
    void serveLoop();
    void handleClient(int clientFd);
    std::string buildHtmlPage() const;
    std::string handleSubmit(const std::string& body, int& statusOut);
    void deriveKey(bool qrMode, const std::string& codeInput, uint8_t keyOut[32]) const;
    void openFirewall(uint16_t port);
    void closeFirewall(uint16_t port);

    Options opts_;
    Checker checker_;
    std::function<void()> onPaired_;

    std::string host_;
    uint16_t port_ = 0;
    uint8_t qrSecret_[16]{};
    uint8_t salt_[26]{};
    std::string qrSecretB64_;
    std::string code_;  // 6 uppercase unambiguous chars (e.g. "K7X9M2")

    int listenFd_ = -1;
    int wakePipe_[2] = {-1, -1};
    bool firewallOpened_ = false;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopFlag_{false};
    std::thread thread_;

    std::mutex mu_;
    int badAttempts_ = 0;
    std::optional<PairResult> result_;
};

}  // namespace zk
