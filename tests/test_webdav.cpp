#include <doctest/doctest.h>

#include "fake_http.h"
#include "sync/webdav.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace zk;
using zk::test::FakeHttp;
namespace fs = std::filesystem;

namespace {

const std::string kBase = "https://dav.example.ts.net:8443/zotero/";
const std::string kMd5 = "2eb101e67bfe381e248ca110b5aee500";

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

struct Rig {
    FakeHttp http;
    WebDav dav{http, kBase, "zuser", "zpass"};
    fs::path dest;
    Rig() {
        char tmpl[] = "/tmp/zk-dav-XXXXXX";
        dest = mkdtemp(tmpl);
    }
    ~Rig() { fs::remove_all(dest); }

    AttachmentRecord attachment(std::string md5 = kMd5) {
        AttachmentRecord a;
        a.key = "ABCD1234";
        a.parentKey = "BOOK0001";
        a.contentType = "application/epub+zip";
        a.filename = "book.epub";
        a.md5 = std::move(md5);
        a.linkMode = "imported_file";
        a.mtime = 1700000000000;
        return a;
    }
    void serveFixture() {
        http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.prop")));
        http.expect("GET", kBase + "ABCD1234.zip", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.zip")));
    }
    bool destEmpty() const { return fs::is_empty(dest); }
};

}  // namespace

TEST_CASE("webdav: .prop parsing") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.prop")));
    UserError err;
    auto p = rig.dav.prop("ABCD1234", &err);
    REQUIRE(p);
    CHECK(p->mtime == 1700000000000);
    CHECK(p->hash == kMd5);
    CHECK(rig.http.sent[0].user == "zuser");
    CHECK(rig.http.sent[0].password == "zpass");
}

TEST_CASE("webdav: download extracts the file and verifies its MD5") {
    Rig rig;
    rig.serveFixture();
    UserError err;
    REQUIRE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    const fs::path file = rig.dest / "ABCD1234" / "book.epub";
    REQUIRE(fs::exists(file));
    CHECK(slurp(file.string()) == slurp("tests/data/epub/waste-land-poetry.epub"));
    struct stat st {};
    REQUIRE(::stat(file.c_str(), &st) == 0);
    CHECK(st.st_mtime == 1700000000);
    CHECK(fs::directory_iterator(rig.dest)->path().filename() == "ABCD1234");  // no temp files left
    CHECK(std::distance(fs::directory_iterator(rig.dest), fs::directory_iterator()) == 1);
    for (const auto& r : rig.http.sent) {
        CHECK(r.method == "GET");
        CHECK(r.user == "zuser");
    }
}

TEST_CASE("webdav: a large file isn't cut off by a limit on the whole download; only a stall ends it") {
    Rig rig;
    rig.serveFixture();
    UserError err;
    REQUIRE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    bool zip = false;
    for (const auto& r : rig.http.sent)
        if (r.url.size() > 4 && r.url.compare(r.url.size() - 4, 4, ".zip") == 0) {
            zip = true;
            CHECK(r.timeoutS == 0);
            CHECK(r.stallSeconds == kFileStallSeconds);
        }
    CHECK(zip);
}

TEST_CASE("webdav: a wrong MD5 is a Checksum error and leaves nothing behind") {
    Rig rig;
    rig.serveFixture();
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment("00000000000000000000000000000000"), rig.dest.string(), &err));
    CHECK(err.kind == ErrorKind::Checksum);
    CHECK(err.message.find("book.epub") != std::string::npos);
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: a missing .prop is NotOnServer") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::status(404));
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    CHECK(err.kind == ErrorKind::NotOnServer);
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: a refused login is WebDavLogin") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::status(401));
    UserError err;
    CHECK_FALSE(rig.dav.prop("ABCD1234", &err));
    CHECK(err.kind == ErrorKind::WebDavLogin);
}

TEST_CASE("webdav: a broken zip is reported and leaves nothing behind") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.prop")));
    rig.http.expect("GET", kBase + "ABCD1234.zip", FakeHttp::ok("this is not a zip"));
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    CHECK(err.kind != ErrorKind::None);
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: a missing .zip after the .prop is NotOnServer") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.prop")));
    rig.http.expect("GET", kBase + "ABCD1234.zip", FakeHttp::status(404));
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    CHECK(err.kind == ErrorKind::NotOnServer);
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: a hostile or odd filename never leaves the attachment's folder") {
    for (const std::string name : {"../../escape.epub", "/tmp/zk-abs-escape.epub", "", "..", "sub/dir.epub"}) {
        Rig rig;
        rig.serveFixture();
        AttachmentRecord a = rig.attachment();
        a.filename = name;
        UserError err;
        INFO("filename: " << name);
        REQUIRE(rig.dav.download(a, rig.dest.string(), &err));
        const fs::path saved = rig.dest / "ABCD1234" / localFileName(a);
        CHECK(fs::exists(saved));
        CHECK(saved.parent_path() == rig.dest / "ABCD1234");
        CHECK(std::distance(fs::directory_iterator(rig.dest), fs::directory_iterator()) == 1);
        CHECK_FALSE(fs::exists(rig.dest.parent_path() / "escape.epub"));
        CHECK_FALSE(fs::exists("/tmp/zk-abs-escape.epub"));
    }
    AttachmentRecord a;
    a.key = "ABCD1234";
    a.contentType = "application/epub+zip";
    CHECK(localFileName(a) == "ABCD1234.epub");
    a.filename = "../x/Book.epub";
    CHECK(localFileName(a) == "Book.epub");
}

TEST_CASE("webdav: not enough space is reported as DiskFull before unpacking") {
    Rig rig;
    rig.serveFixture();
    rig.dav.setFreeSpaceProbe([](const std::string&) { return uint64_t{1000}; });  // 1 KB free
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    CHECK(err.kind == ErrorKind::DiskFull);
    CHECK(err.message == "Not enough space for book.epub.");
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: a failed write during the download is DiskFull when the disk is full") {
    Rig rig;
    rig.http.expect("GET", kBase + "ABCD1234.prop", FakeHttp::ok(slurp("tests/data/webdav/ABCD1234.prop")));
    HttpResponse writeFailed;
    writeFailed.curlCode = 23;
    writeFailed.curlError = "Failure writing output to destination";
    rig.http.expect("GET", kBase + "ABCD1234.zip", writeFailed);
    rig.dav.setFreeSpaceProbe([](const std::string&) { return uint64_t{0}; });
    UserError err;
    CHECK_FALSE(rig.dav.download(rig.attachment(), rig.dest.string(), &err));
    CHECK(err.kind == ErrorKind::DiskFull);
    CHECK(rig.destEmpty());
}

TEST_CASE("webdav: the address as Zotero desktop takes it gets its zotero/ folder") {
    // Zotero desktop's setting is the server address; it adds zotero/ itself.
    for (const std::string url : {"https://dav.example.com/files", "https://dav.example.com/files/"}) {
        FakeHttp http;
        WebDav dav{http, url, "u", "p"};
        http.expect("GET", "https://dav.example.com/files/zotero/ABCD1234.prop", FakeHttp::status(404));
        UserError err;
        CHECK_FALSE(dav.prop("ABCD1234", &err));
        CHECK(err.kind == ErrorKind::NotOnServer);
    }
    // Already naming the folder: used as it is.
    for (const std::string url : {"https://dav.example.com/zotero", "https://dav.example.com/zotero/"}) {
        FakeHttp http;
        WebDav dav{http, url, "u", "p"};
        http.expect("GET", "https://dav.example.com/zotero/ABCD1234.prop", FakeHttp::status(404));
        UserError err;
        CHECK_FALSE(dav.prop("ABCD1234", &err));
        CHECK(err.kind == ErrorKind::NotOnServer);
    }
}

TEST_CASE("webdav: TLS options scope to WebDAV requests and only skip verifyHost for IP literals with a pin") {
    // Domain host with CA + pin: verifyHost stays true.
    {
        FakeHttp http;
        WebDav dav{http, "https://dav.example.com/zotero/", "u", "p",
                   WebDavTls{"/mnt/us/zotero/ca.pem", "sha256//pin123="}};
        http.expect("PROPFIND", "https://dav.example.com/zotero/", FakeHttp::status(207));
        UserError err;
        REQUIRE(dav.check(&err));
        REQUIRE(http.sent.size() == 1);
        CHECK(http.sent[0].caBundle == "/mnt/us/zotero/ca.pem");
        CHECK(http.sent[0].pinnedPubkey == "sha256//pin123=");
        CHECK(http.sent[0].verifyHost);
    }
    // IPv4 literal with pin: verifyHost is false on PROPFIND and GET.
    {
        FakeHttp http;
        WebDav dav{http, "https://203.0.113.10:8443/zotero/", "u", "p",
                   WebDavTls{"", "sha256//pin123="}};
        http.expect("PROPFIND", "https://203.0.113.10:8443/zotero/", FakeHttp::status(207));
        http.expect("GET", "https://203.0.113.10:8443/zotero/ABCD1234.prop", FakeHttp::status(404));
        UserError err;
        REQUIRE(dav.check(&err));
        CHECK_FALSE(dav.prop("ABCD1234", &err));
        REQUIRE(http.sent.size() == 2);
        for (const auto& r : http.sent) {
            CHECK(r.caBundle.empty());
            CHECK(r.pinnedPubkey == "sha256//pin123=");
            CHECK_FALSE(r.verifyHost);
        }
    }
    // IPv6 literal with pin: verifyHost is false.
    {
        FakeHttp http;
        WebDav dav{http, "https://[::1]:8443/zotero/", "u", "p", WebDavTls{"/tmp/ca.pem", "sha256//pin123="}};
        http.expect("PROPFIND", "https://[::1]:8443/zotero/", FakeHttp::status(207));
        UserError err;
        REQUIRE(dav.check(&err));
        REQUIRE(http.sent.size() == 1);
        CHECK(http.sent[0].caBundle == "/tmp/ca.pem");
        CHECK_FALSE(http.sent[0].verifyHost);
    }
    // IP literal with CA only (no pin): verifyHost stays true (cert must carry IP SAN).
    {
        FakeHttp http;
        WebDav dav{http, "https://203.0.113.10:8443/zotero/", "u", "p", WebDavTls{"/mnt/us/zotero/ca.pem", ""}};
        http.expect("PROPFIND", "https://203.0.113.10:8443/zotero/", FakeHttp::status(207));
        UserError err;
        REQUIRE(dav.check(&err));
        REQUIRE(http.sent.size() == 1);
        CHECK(http.sent[0].caBundle == "/mnt/us/zotero/ca.pem");
        CHECK(http.sent[0].pinnedPubkey.empty());
        CHECK(http.sent[0].verifyHost);
    }
}
