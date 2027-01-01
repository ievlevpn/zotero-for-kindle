#include <doctest/doctest.h>

#include "fake_nav.h"
#include "monocypher/monocypher.h"
#include "net/pair_server.h"
#include "screens/home.h"
#include "screens/setup.h"
#include "store/db.h"
#include "ui/canvas.h"
#include "ui/qr.h"
#include "ui/text.h"

#include <arpa/inet.h>
#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using namespace zk;
using namespace zk::test;
using nlohmann::json;

namespace {

std::string hexEncode(const uint8_t* data, size_t n) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

bool hexDecode(const std::string& s, uint8_t* dst, size_t n) {
    if (s.size() != n * 2) return false;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < n; ++i) {
        const int hi = nib(s[i * 2]), lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        dst[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string b64Encode(const uint8_t* data, size_t len) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t a = data[i];
        const uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t v = (a << 16) | (b << 8) | c;
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        out.push_back((i + 1 < len) ? kTab[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kTab[v & 63] : '=');
    }
    return out;
}

std::vector<uint8_t> b64UrlDecode(const std::string& in) {
    std::vector<uint8_t> out;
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
        const int v = val(ch);
        if (v < 0) continue;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

std::pair<int, std::string> httpRequest(uint16_t port, const std::string& method, const std::string& path,
                                        const std::string& body = "") {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == 0);

    std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!body.empty()) {
        req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n" + body;
    REQUIRE(::send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size()));

    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    const size_t sp = resp.find(' ');
    const int status = sp == std::string::npos ? 0 : std::atoi(resp.c_str() + sp + 1);
    const size_t sep = resp.find("\r\n\r\n");
    return {status, sep == std::string::npos ? std::string{} : resp.substr(sep + 4)};
}

std::string makeEncryptedBody(const std::string& mode, const uint8_t key[32], const std::string& plaintext) {
    const uint8_t nonce[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    std::vector<uint8_t> ct(plaintext.size());
    uint8_t tag[16]{};
    crypto_aead_ctx ctx{};
    crypto_aead_init_ietf(&ctx, key, nonce);
    const char* aad = "zk-pair-v1";
    crypto_aead_write(&ctx, ct.data(), tag, reinterpret_cast<const uint8_t*>(aad), std::strlen(aad),
                      reinterpret_cast<const uint8_t*>(plaintext.data()), plaintext.size());
    json j = {{"mode", mode}, {"nonce", hexEncode(nonce, 12)}, {"tag", hexEncode(tag, 16)}, {"ct", b64Encode(ct.data(), ct.size())}};
    return j.dump();
}

}  // namespace

TEST_CASE("qr: encodes versions 1..6 with valid finder, timing, and dark module") {
    CHECK_FALSE(encodeQr(""));
    CHECK_FALSE(encodeQr(std::string(107, 'a')));

    const std::vector<std::pair<std::string, int>> cases = {
        {"hello", 21},
        {"http://192.168.1.42:8473", 25},
        {"http://192.168.1.42:8473/#dGVzdHBhaXJrZXkxMjM0NTY", 33},
        {std::string(78, 'x'), 37},
        {std::string(100, 'y'), 41},
    };
    for (const auto& [txt, expectedSize] : cases) {
        auto qr = encodeQr(txt);
        REQUIRE(qr);
        CHECK(qr->size == expectedSize);
        // Three 7x7 finder corners: outer ring dark, inner ring light, 3x3 center dark
        for (const auto& [ox, oy] : std::vector<std::pair<int, int>>{{0, 0}, {qr->size - 7, 0}, {0, qr->size - 7}}) {
            CHECK(qr->at(ox, oy));
            CHECK_FALSE(qr->at(ox + 1, oy + 1));
            CHECK(qr->at(ox + 3, oy + 3));
        }
        // Timing patterns alternate on row 6 and column 6
        for (int i = 8; i < qr->size - 8; ++i) {
            CHECK(qr->at(i, 6) == ((i % 2) == 0));
            CHECK(qr->at(6, i) == ((i % 2) == 0));
        }
        // Always-dark module at (8, size - 8)
        CHECK(qr->at(8, qr->size - 8));
    }

    // Smoke-test Cairo rendering with integer quiet zone
    auto qr = encodeQr("http://192.168.1.42:8473/#dGVzdHBhaXJrZXkxMjM0NTY");
    REQUIRE(qr);
    Canvas c(400, 400);
    drawQr(c.cr(), *qr, {20, 20, 360, 360});
}

TEST_CASE("pair server: serves setup wizard and decrypts QR and 6-char code submissions") {
    PairServer srv;
    std::atomic<int> pairedCalls{0};
    PairServer::Options opts;
    opts.bindHost = "127.0.0.1";
    opts.preferredPort = 0;
    opts.manageFirewall = false;
    auto checker = [](Config& c, std::string* name) -> UserError {
        if (c.apiKey == "badkey") return {ErrorKind::ApiKeyRejected, "Zotero rejected the API key.", "403"};
        c.userId = 777;
        if (name) *name = "pavel";
        return {};
    };
    REQUIRE(srv.start(opts, checker, [&] { ++pairedCalls; }));
    REQUIRE(srv.port() > 0);
    CHECK(srv.displayCode().size() == 7);  // XXX-XXX

    // 1. GET / returns HTML with pre-filled Zotero key creation link & salt
    auto [st0, html] = httpRequest(srv.port(), "GET", "/");
    CHECK(st0 == 200);
    CHECK(html.find("zotero.org/settings/keys/new?name=Kindle&amp;library_access=1&amp;write_access=1") != std::string::npos);
    const size_t saltPos = html.find("const SALT_HEX=\"");
    REQUIRE(saltPos != std::string::npos);
    const std::string saltHex = html.substr(saltPos + 16, 52);
    uint8_t salt[26]{};
    REQUIRE(hexDecode(saltHex, salt, 26));

    // 2. Wrong 6-char code is rejected with 403
    uint8_t wrongKey[32]{};
    std::memcpy(wrongKey, "AAAAAA", 6);
    std::memcpy(wrongKey + 6, salt, 26);
    auto [stWrong, respWrong] = httpRequest(srv.port(), "POST", "/submit",
                                            makeEncryptedBody("code", wrongKey, R"({"apiKey":"goodkey123"})"));
    CHECK(stWrong == 403);
    CHECK(pairedCalls.load() == 0);

    // 3. Valid 6-char code with rejected Zotero API key returns 400 and forwards the error message
    std::string rawCode;
    for (char ch : srv.displayCode())
        if (ch != '-') rawCode.push_back(ch);
    uint8_t codeKey[32]{};
    std::memcpy(codeKey, rawCode.data(), 6);
    std::memcpy(codeKey + 6, salt, 26);
    auto [stBadKey, respBadKey] = httpRequest(srv.port(), "POST", "/submit",
                                              makeEncryptedBody("code", codeKey, R"({"apiKey":"badkey"})"));
    CHECK(stBadKey == 400);
    CHECK(respBadKey.find("Zotero rejected the API key.") != std::string::npos);
    CHECK(pairedCalls.load() == 0);

    // 4. Valid QR fragment secret decrypts, validates, resolves userId, and delivers PairResult!
    const std::string qurl = srv.qrUrl();
    const size_t hashPos = qurl.find('#');
    REQUIRE(hashPos != std::string::npos);
    auto qrSecret = b64UrlDecode(qurl.substr(hashPos + 1));
    REQUIRE(qrSecret.size() == 16);
    uint8_t qrKey[32]{};
    std::memcpy(qrKey, qrSecret.data(), 16);
    std::memcpy(qrKey + 16, salt, 16);
    auto [stOk, respOk] = httpRequest(
        srv.port(), "POST", "/submit",
        makeEncryptedBody("qr", qrKey,
                          R"({"apiKey":"goodkey123","webdavUrl":"https://dav.example.org/","webdavUser":"u","webdavPassword":"p","webdavCaBundle":" /mnt/us/zotero/ca.pem ","webdavPinnedPubkey":" sha256//pin= "})"));
    CHECK(stOk == 200);
    CHECK(respOk.find("\"ok\":true") != std::string::npos);
    CHECK(respOk.find("pavel") != std::string::npos);
    CHECK(pairedCalls.load() == 1);

    auto res = srv.takeResult();
    REQUIRE(res);
    CHECK(res->config.userId == 777);
    CHECK(res->config.apiKey == "goodkey123");
    CHECK(res->config.webdavUrl == "https://dav.example.org/");
    CHECK(res->config.webdavCaBundle == "/mnt/us/zotero/ca.pem");
    CHECK(res->config.webdavPinnedPubkey == "sha256//pin=");
    CHECK(res->accountName == "pavel");
    srv.stop();
}

TEST_CASE("setup: switches between QR Pair mode and Manual mode cleanly") {
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    SetupScreen setup(Config{}, false, "/tmp/zk-onboarding-test",
                      [](Config&, std::string*) { return UserError{}; }, [](const Config&, Nav&) {});
    setup.setPreviewPair("http://192.168.1.42:8473", "http://192.168.1.42:8473/#dGVzdHBhaXJrZXkxMjM0NTY", "K7X-9M2");
    setup.onShow(nav);
    CHECK(setup.mode() == SetupScreen::Mode::Pair);

    // Tap "Type API key on Kindle" -> Manual mode
    setup.onGesture(tapAt(setup.switchModeRect().center()), nav);
    CHECK(setup.mode() == SetupScreen::Mode::Manual);
    CHECK_FALSE(setup.webdavExpanded());

    // Tap "Pair with phone or computer" -> back to Pair mode
    setup.onGesture(tapAt(setup.switchModeRect().center()), nav);
    CHECK(setup.mode() == SetupScreen::Mode::Pair);
}

TEST_CASE("home: renders first-sync welcome card with live item and collection counts") {
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    SyncStatus status;
    HomeActions acts;
    acts.accountName = [] { return std::string("Pavel"); };
    HomeScreen home(status, acts, [] { return int64_t{1000}; });
    home.onShow(nav);

    SyncEvent ev;
    ev.kind = SyncEvent::Kind::SyncProgress;
    ev.progress = {"items", 350, 1240, 0, ""};
    home.onSyncEvent(ev, nav);
    CHECK(status.syncing());
    CHECK(status.progress().done == 350);
    CHECK(status.progress().total == 1240);

    Canvas c(1236, 1547);
    home.draw(c);
}
