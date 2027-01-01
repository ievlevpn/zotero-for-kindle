#include <doctest/doctest.h>

#include "net/http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

using namespace zk;
namespace fs = std::filesystem;

namespace {

// One connection on 127.0.0.1: answers 200 with a body of `size` bytes, sent in `chunk`-byte
// pieces every `everyMs`; stops sending after `sendBytes` (then holds the connection open for up
// to `holdMs`, or until it goes).
struct TrickleServer {
    int fd = -1, port = 0;
    std::atomic<bool> done{false};
    std::thread t;
    TrickleServer(size_t size, size_t sendBytes, size_t chunk, int everyMs, int holdMs) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        socklen_t len = sizeof a;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        ::listen(fd, 1);
        t = std::thread([=, this] {
            const int c = ::accept(fd, nullptr, nullptr);
            if (c < 0) return;
            char buf[2048];
            (void)::recv(c, buf, sizeof buf, 0);
            const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(size) + "\r\n\r\n";
            (void)::send(c, head.data(), head.size(), 0);
            const std::string piece(chunk, 'x');
            for (size_t sent = 0; sent < sendBytes; sent += chunk) {
                (void)::send(c, piece.data(), std::min(chunk, sendBytes - sent), 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(everyMs));
            }
            for (int ms = 0; ms < holdMs && !done; ms += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ::close(c);
        });
    }
    ~TrickleServer() {
        done = true;
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
        if (t.joinable()) t.join();
    }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/f"; }
};

}  // namespace

TEST_CASE("curl http: with a stall limit and no total limit, a download that keeps moving completes; a stalled one ends") {
    CurlHttp curl("");
    SUBCASE("moving") {
        TrickleServer srv(1500, 1500, 100, 100, 0);  // 1.5 s at 1 KB/s
        HttpRequest r;
        r.url = srv.url();
        r.noProxy = true;
        r.timeoutS = 0;
        r.stallSeconds = 1;
        r.stallBytesPerS = 10;
        const HttpResponse resp = curl.send(r);
        CHECK(resp.curlCode == 0);
        CHECK(resp.status == 200);
        CHECK(resp.body.size() == 1500);
    }
    SUBCASE("stalled") {
        TrickleServer srv(100000, 100, 100, 0, 10000);  // a little, then nothing
        HttpRequest r;
        r.url = srv.url();
        r.noProxy = true;
        r.timeoutS = 0;
        r.stallSeconds = 1;
        r.stallBytesPerS = 1000;
        const auto t0 = std::chrono::steady_clock::now();
        const HttpResponse resp = curl.send(r);
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        CHECK(resp.curlCode == 28);  // CURLE_OPERATION_TIMEDOUT
        CHECK(s < 8.0);  // the stall limit ended it, not the server closing (at 10 s)
    }
}

TEST_CASE("curl http: only a lookup that ran out of time counts as a lookup timeout") {
    CHECK(resolveTimedOut(28, "Resolving timed out after 10002 milliseconds"));
    CHECK_FALSE(resolveTimedOut(28, "Connection timed out after 10002 milliseconds"));
    CHECK_FALSE(resolveTimedOut(28, "Operation timed out after 10002 milliseconds with 0 bytes received"));
    CHECK_FALSE(resolveTimedOut(6, "Resolving timed out after 10002 milliseconds"));
    CHECK_FALSE(resolveTimedOut(28, nullptr));
}

TEST_CASE("curl http: a failed request still answers, with curl's code and error") {
    CurlHttp http("");
    HttpRequest req;
    req.url = "http://127.0.0.1:1/x";  // nothing listens on port 1
    const HttpResponse r = http.send(req);
    CHECK(r.curlCode == 7);
    CHECK_FALSE(r.curlError.empty());
}

namespace {

std::string runOut(const std::string& cmd) {
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return {};
    std::string out;
    char buf[256];
    while (size_t n = std::fread(buf, 1, sizeof buf, p)) out.append(buf, n);
    ::pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

// Local HTTPS server on 127.0.0.1 using Python's stdlib ssl + http.server, killed on destruction.
struct LocalHttpsServer {
    pid_t pid = -1;
    int port = 0;

    LocalHttpsServer(const fs::path& cert, const fs::path& key, const fs::path& portFile) {
        const std::string script =
            "import http.server, os, ssl, sys\n"
            "class H(http.server.BaseHTTPRequestHandler):\n"
            "  def do_GET(self):\n"
            "    self.send_response(200)\n"
            "    self.send_header('Content-Length', '2')\n"
            "    self.end_headers()\n"
            "    self.wfile.write(b'ok')\n"
            "  def log_message(self, *a): pass\n"
            "s = http.server.HTTPServer(('127.0.0.1', 0), H)\n"
            "ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)\n"
            "ctx.load_cert_chain(sys.argv[1], sys.argv[2])\n"
            "s.socket = ctx.wrap_socket(s.socket, server_side=True)\n"
            "tmp = sys.argv[3] + '.tmp'\n"
            "with open(tmp, 'w') as f: f.write(str(s.server_address[1]))\n"
            "os.replace(tmp, sys.argv[3])\n"
            "s.serve_forever()\n";
        pid = ::fork();
        if (pid == 0) {
            ::execlp("python3", "python3", "-c", script.c_str(), cert.c_str(), key.c_str(), portFile.c_str(), nullptr);
            _exit(127);
        }
        for (int i = 0; i < 200; ++i) {
            std::ifstream in(portFile);
            if (in >> port && port > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }

    ~LocalHttpsServer() {
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int st = 0;
            ::waitpid(pid, &st, 0);
        }
    }

    std::string url() const { return "https://127.0.0.1:" + std::to_string(port) + "/ok"; }
};

}  // namespace

TEST_CASE("curl http: per-request caBundle and pinnedPubkey work and stay scoped to that request") {
    char tmpl[] = "/tmp/zk-tls-XXXXXX";
    const fs::path dir = mkdtemp(tmpl);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() { fs::remove_all(p); }
    } cleanup{dir};

    const fs::path ipCert = dir / "ip.crt";
    const fs::path ipKey = dir / "ip.key";
    const fs::path domCert = dir / "dom.crt";
    const fs::path domKey = dir / "dom.key";

    REQUIRE(std::system(("openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=127.0.0.1 "
                         "-addext subjectAltName=IP:127.0.0.1 -keyout " + ipKey.string() + " -out " + ipCert.string() +
                         " 2>/dev/null")
                            .c_str()) == 0);
    REQUIRE(std::system(("openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=webdav.example.test "
                         "-addext subjectAltName=DNS:webdav.example.test -keyout " + domKey.string() + " -out " +
                         domCert.string() + " 2>/dev/null")
                            .c_str()) == 0);

    const std::string domPin = "sha256//" + runOut("openssl x509 -in " + domCert.string() +
                                                   " -pubkey -noout | openssl pkey -pubin -outform der | "
                                                   "openssl dgst -sha256 -binary | openssl enc -base64");
    REQUIRE(domPin.size() > 20);

    CurlHttp http("");

    // 1. Custom CA bundle with IP SAN succeeds, and does not leak to a subsequent default request.
    {
        LocalHttpsServer srv(ipCert, ipKey, dir / "port1");
        REQUIRE(srv.port > 0);

        HttpRequest withCa;
        withCa.url = srv.url();
        withCa.noProxy = true;
        withCa.caBundle = ipCert.string();
        const HttpResponse r1 = http.send(withCa);
        CHECK(r1.curlCode == 0);
        CHECK(r1.status == 200);
        CHECK(r1.body == "ok");

        // Same CurlHttp handle without caBundle must reject the self-signed cert (no handle/connection leak).
        HttpRequest withoutCa;
        withoutCa.url = srv.url();
        withoutCa.noProxy = true;
        const HttpResponse r2 = http.send(withoutCa);
        CHECK(r2.curlCode == 60);  // CURLE_PEER_FAILED_VERIFICATION

        // Missing CA bundle fails with CURLE_SSL_CACERT_BADFILE (77).
        HttpRequest badCa;
        badCa.url = srv.url();
        badCa.noProxy = true;
        badCa.caBundle = (dir / "does-not-exist.pem").string();
        const HttpResponse r3 = http.send(badCa);
        CHECK(r3.curlCode == 77);
    }

    // 2. Domain-only cert over IP-direct: fails CN check unless pinnedPubkey + verifyHost=false.
    {
        LocalHttpsServer srv(domCert, domKey, dir / "port2");
        REQUIRE(srv.port > 0);

        // Custom CA alone still enforces hostname/IP SAN matching -> fails with curl 60.
        HttpRequest caOnly;
        caOnly.url = srv.url();
        caOnly.noProxy = true;
        caOnly.caBundle = domCert.string();
        CHECK(http.send(caOnly).curlCode == 60);

        // verifyHost=false WITHOUT a public-key pin is refused -> still fails with curl 60.
        HttpRequest noPin = caOnly;
        noPin.verifyHost = false;
        CHECK(http.send(noPin).curlCode == 60);

        // Wrong pin -> fails with CURLE_SSL_PINNEDPUBKEYNOTMATCH (90).
        HttpRequest wrongPin = caOnly;
        wrongPin.verifyHost = false;
        wrongPin.pinnedPubkey = "sha256//AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
        CHECK(http.send(wrongPin).curlCode == 90);

        // Matching pin + verifyHost=false on IP literal -> succeeds!
        HttpRequest pinned = caOnly;
        pinned.verifyHost = false;
        pinned.pinnedPubkey = domPin;
        const HttpResponse ok = http.send(pinned);
        CHECK(ok.curlCode == 0);
        CHECK(ok.status == 200);
        CHECK(ok.body == "ok");
    }

    // 3. Plain http:// with custom CA or public-key pin is refused (never silently skips TLS).
    {
        HttpRequest plainCa;
        plainCa.url = "http://127.0.0.1:1/x";
        plainCa.noProxy = true;
        plainCa.caBundle = ipCert.string();
        CHECK(http.send(plainCa).curlCode == 1);  // CURLE_UNSUPPORTED_PROTOCOL

        HttpRequest plainPin;
        plainPin.url = "http://127.0.0.1:1/x";
        plainPin.noProxy = true;
        plainPin.pinnedPubkey = domPin;
        CHECK(http.send(plainPin).curlCode == 1);  // CURLE_UNSUPPORTED_PROTOCOL
    }
}
