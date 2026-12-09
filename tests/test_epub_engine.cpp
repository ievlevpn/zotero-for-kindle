#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/stat.h>

#include "test_paths.h"
#include "docs/engine_factory.h"
#include "golden.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

using namespace zk;
using json = nlohmann::json;

namespace {

EngineEnv env() { return {"third_party/crengine/cr3gui/data", {"assets/fonts-device"}, test::creCacheDir()}; }

std::unique_ptr<DocumentEngine> openBook(const std::string& name, UserError* err = nullptr) {
    UserError e;
    auto engine = loadEngine(DocType::Epub, env(), &e);
    REQUIRE_MESSAGE(engine, e.details);
    if (!engine->open("tests/data/epub/" + name, err ? err : &e)) return nullptr;
    return engine;
}

int ink(const PageImage& p) {
    int n = 0;
    for (uint8_t g : p.gray) n += g < 100;
    return n;
}

std::vector<AnnotationRecord> zoteroHighlights(const std::string& book, size_t count) {
    std::ifstream in("tests/data/cfi/" + book + ".zotero.json");
    json records = json::parse(in);
    std::vector<AnnotationRecord> out;
    for (size_t i = 0; i < records.size() && out.size() < count; i += records.size() / count) {
        AnnotationRecord a;
        a.key = "ANN" + std::to_string(i);
        a.type = i % 2 ? "underline" : "highlight";
        a.color = "#ffd400";
        a.position = json{{"type", "FragmentSelector"}, {"value", records[i]["cfi"]}}.dump();
        out.push_back(a);
    }
    return out;
}

}  // namespace

TEST_CASE("epub engine: pages, positions and re-pagination") {
    auto e = openBook("pride-and-prejudice.epub");
    REQUIRE(e);
    CHECK(e->pageCount() > 100);
    CHECK(ink(e->render(10)) > 1000);
    const DocPosition pos = e->positionOfPage(57);
    CHECK_FALSE(pos.value.empty());
    CHECK(e->pageOf(pos) == 57);
    const int before = e->pageCount();
    Layout bigger;
    bigger.sizePt = 12;
    e->setLayout(bigger);
    CHECK(e->pageCount() > before);
    const int moved = e->pageOf(pos);
    CHECK(moved > 57);
    // The same passage is on that page: its position is between this page's start and the next.
    CHECK(e->pageOf(e->positionOfPage(moved)) == moved);
}

TEST_CASE("epub engine: contents, chapters, search and words") {
    auto e = openBook("pride-and-prejudice.epub");
    REQUIRE(e);
    auto toc = e->toc();
    REQUIRE(toc.size() > 10);
    int ch3 = -1;
    for (const auto& t : toc)
        if (t.title.find("III") != std::string::npos || t.title.find("3") != std::string::npos) {
            ch3 = t.page;
            break;
        }
    REQUIRE(ch3 > 0);
    CHECK(e->chapterAt(ch3 + 1) == e->chapterAt(ch3));
    CHECK_FALSE(e->chapterAt(ch3).empty());
    auto hits = e->search("Bingley", 10);
    REQUIRE(hits.size() == 10);
    for (const auto& h : hits) CHECK(h.snippet.find("Bingley") != std::string::npos);
    CHECK(hits[1].page >= hits[0].page);
    CHECK(e->wordsBetween(10, 12) > 200);
}

TEST_CASE("epub engine: Zotero highlights land on their pages") {
    auto e = openBook("pride-and-prejudice.epub");
    REQUIRE(e);
    auto anns = zoteroHighlights("pride-and-prejudice", 3);
    REQUIRE(anns.size() == 3);
    for (const auto& a : anns) {
        const int page = e->pageOfAnnotation(a);
        REQUIRE(page >= 0);
        auto boxes = e->highlights(page, {a});
        REQUIRE_FALSE(boxes.empty());
        for (const auto& b : boxes) {
            CHECK(b.annotationKey == a.key);
            CHECK(b.rect.x >= 0);
            CHECK(b.rect.y >= 0);
            CHECK(b.rect.x + b.rect.w <= 1236);
            CHECK(b.rect.y + b.rect.h <= 1487);
            CHECK(b.shade == 220);
            CHECK(b.underline == (a.type == "underline"));
        }
    }
    AnnotationRecord lost = anns[0];
    lost.position = R"j({"type":"FragmentSelector","value":"epubcfi(/6/1998!/4/2/1:0)"})j";
    CHECK(e->pageOfAnnotation(lost) == -1);
    CHECK(e->highlights(5, {lost}).empty());
}

TEST_CASE("epub engine: damaged, protected and TOC-less books") {
    UserError err;
    CHECK_FALSE(openBook("broken.epub", &err));
    CHECK(err.message == "This EPUB is damaged and can't be opened.");
    CHECK_FALSE(openBook("drm.epub", &err));
    CHECK(err.message == "This EPUB is protected (DRM) and can't be opened.");
    auto plain = openBook("no-toc.epub");
    REQUIRE(plain);
    CHECK_NOTHROW(plain->toc());  // crengine may build a fallback TOC from the spine
    CHECK(plain->pageCount() >= 1);
}

TEST_CASE("epub engine: Russian text hyphenates with the dictionary (golden)") {
    if (!std::filesystem::exists("assets/fonts-device/Bookerly-Regular.ttf")) return;
    auto e = openBook("problems-1001-ru.epub");
    REQUIRE(e);
    PageImage p = e->render(30);
    Canvas c(p.width, p.height);
    unsigned char* data = cairo_image_surface_get_data(c.surface());
    const int stride = cairo_image_surface_get_stride(c.surface());
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x) {
            const uint8_t g = p.gray[static_cast<size_t>(y) * p.width + x];
            reinterpret_cast<uint32_t*>(data + y * stride)[x] = 0xff000000u | (g << 16) | (g << 8) | g;
        }
    cairo_surface_mark_dirty(c.surface());
    test::checkGolden(c, "tests/golden/epub-ru-p30.png");
}

TEST_CASE("epub engine: a book with a non-Latin file name opens") {
    namespace fs = std::filesystem;
    const fs::path dir = test::uniqueTempPath("zk-ru-name");
    fs::create_directories(dir);
    const fs::path copy = dir / "Соловьёв и Ларионов.epub";
    fs::copy_file("tests/data/epub/alice-gutenberg-epub3.epub", copy, fs::copy_options::overwrite_existing);
    UserError e;
    auto engine = loadEngine(DocType::Epub, env(), &e);
    REQUIRE(engine);
    CHECK_MESSAGE(engine->open(copy.string(), &e), e.message << " / " << e.details);
    CHECK(engine->pageCount() > 10);
    fs::remove_all(dir);
}

TEST_CASE("engines: a missing file says it's missing, not damaged") {
    UserError e;
    auto epub = loadEngine(DocType::Epub, env(), &e);
    REQUIRE(epub);
    CHECK_FALSE(epub->open("/tmp/zk-no-such-book.epub", &e));
    CHECK(e.message == "This book's file is missing. Open it from the library to download it again.");
    auto pdf = loadEngine(DocType::Pdf, EngineEnv{}, &e);
    REQUIRE(pdf);
    CHECK_FALSE(pdf->open("/tmp/zk-no-such-paper.pdf", &e));
    CHECK(e.message == "This book's file is missing. Open it from the library to download it again.");
}

namespace {
const std::string kCacheDirs[] = {test::creCacheDir(), test::creCacheDir("-fast"), test::creCacheDir("-plugin-lib")};

// Every file in the crengine cache folders the tests use (whichever this process initialised
// first): name -> its last access time and its bytes. Read with a raw read() after the access
// time is taken.
std::map<std::string, std::pair<long, std::string>> cacheSnapshot() {
    std::map<std::string, std::pair<long, std::string>> out;
    for (const auto& dir : kCacheDirs) {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            struct stat st {};
            ::stat(it->path().c_str(), &st);
            out[it->path().string()].first = static_cast<long>(st.st_atime);
        }
    }
    for (auto& [name, entry] : out) {
        std::ifstream in(name, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        entry.second = ss.str();
    }
    return out;
}

// Ages every cache file's access time (keeping its modification time), so that reading it shows:
// with relatime (the default on macOS and Linux) a read then updates the access time.
void ageCacheAccessTimes() {
    for (const auto& dir : kCacheDirs) {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            struct timespec times[2] = {{1000000, 0}, {0, UTIME_OMIT}};
            ::utimensat(AT_FDCWD, it->path().c_str(), times, 0);
        }
    }
}
}  // namespace

TEST_CASE("epub engine: a text-only open neither reads nor writes crengine's document cache") {
    // Two books the reader opened (over 1 MB: crengine caches them), Moby-Dick the older entry.
    for (const char* book : {"moby-dick-se.epub", "gibbon-footnotes.epub"}) {
        auto e = openBook(book);
        REQUIRE(e);
        e->render(0);
    }
    ageCacheAccessTimes();
    const auto before = cacheSnapshot();
    REQUIRE_FALSE(before.empty());
    ageCacheAccessTimes();  // the snapshot itself read them
    {
        UserError err;
        auto e = loadEngine(DocType::Epub, env(), &err);
        REQUIRE(e);
        REQUIRE(e->openForText("tests/data/epub/moby-dick-se.epub", &err));
        std::string text;
        REQUIRE(e->fullText(text, &err));
        CHECK(text.find("Call me Ishmael") != std::string::npos);
    }
    const auto after = cacheSnapshot();
    CHECK(after.size() == before.size());
    for (const auto& [name, entry] : before) {
        CAPTURE(name);
        auto it = after.find(name);
        REQUIRE(it != after.end());
        // No entry read (turning the cache back on reads its index, which stays the same).
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".cr3") == 0) CHECK(it->second.first == entry.first);
        CHECK(it->second.second == entry.second);  // nothing written
    }
    // The reader still opens from (and with) the cache afterwards.
    auto again = openBook("moby-dick-se.epub");
    REQUIRE(again);
    CHECK(again->pageCount() > 100);
}

TEST_CASE("epub engine: e-ink contrast darkens gray HTML text (e.g. Gazette articles) without changing white paper") {
    namespace fs = std::filesystem;
    const fs::path html = test::uniqueTempPath("zk-gazette-contrast") / "article.html";
    fs::create_directories(html.parent_path());
    {
        std::ofstream out(html);
        out << "<!doctype html><html><head><meta charset=\"utf-8\"><style>"
               "body{color:#111} .byline{color:#555}"
               "</style></head><body><h1>On the Absurdity</h1>"
               "<div class=\"byline\">2026-12-07</div>"
               "<p>Sample paragraph text for e-ink contrast check.</p></body></html>";
    }
    UserError err;
    auto e = loadEngine(DocType::Epub, env(), &err);
    REQUIRE(e);
    REQUIRE(e->open(html.string(), &err));
    Layout l;
    l.pdfContrast = 0;
    e->setLayout(l);
    const PageImage raw = e->render(0);
    l.pdfContrast = 2;  // Medium (1.75 gamma)
    e->setLayout(l);
    const PageImage med = e->render(0);
    l.pdfContrast = 3;  // Dark (2.30 gamma)
    e->setLayout(l);
    const PageImage dark = e->render(0);

    REQUIRE(raw.gray.size() == med.gray.size());
    REQUIRE(med.gray.size() == dark.gray.size());
    int64_t sumRaw = 0, sumMed = 0, sumDark = 0;
    int whiteKept = 0;
    for (size_t i = 0; i < raw.gray.size(); ++i) {
        sumRaw += raw.gray[i];
        sumMed += med.gray[i];
        sumDark += dark.gray[i];
        if (raw.gray[i] == 255) {
            CHECK(med.gray[i] == 255);
            ++whiteKept;
        }
    }
    CHECK(whiteKept > 1000);
    CHECK(sumMed < sumRaw);   // Medium visibly darkens mid-tone text/grays
    CHECK(sumDark < sumMed);  // Dark darkens further
    fs::remove_all(html.parent_path());
}
