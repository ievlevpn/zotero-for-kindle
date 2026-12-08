// Reading options from the device round of 2026-11-07: margins that suit the screen, trimmed
// PDF margins, two columns for EPUBs in landscape.

#include <doctest/doctest.h>

#include "test_paths.h"
#include "docs/document.h"
#include "docs/engine_factory.h"
#include "docs/trim_box.h"
#include "screens/settings.h"
#include "ui/canvas.h"

using namespace zk;

namespace {

std::unique_ptr<DocumentEngine> open(DocType t, const std::string& path) {
    UserError err;
    auto e = loadEngine(t, EngineEnv{"third_party/crengine/cr3gui/data", {"assets/fonts-device"}, test::creCacheDir()}, &err);
    REQUIRE_MESSAGE(e, err.details);
    REQUIRE(e->open(path, &err));
    return e;
}

Rect inkBox(const PageImage& img) {
    int x0 = img.width, y0 = img.height, x1 = -1, y1 = -1;
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x)
            if (img.gray[static_cast<size_t>(y) * img.width + x] < 128) {
                x0 = std::min(x0, x);
                y0 = std::min(y0, y);
                x1 = std::max(x1, x);
                y1 = std::max(y1, y);
            }
    return x1 < 0 ? Rect{} : Rect{x0, y0, x1 - x0 + 1, y1 - y0 + 1};
}

}  // namespace

TEST_CASE("margins: four sizes as a share of the page width; the PW5's three are as before") {
    CHECK(marginPxFor(0, 1236) == 40);
    CHECK(marginPxFor(1, 1236) == 60);
    CHECK(marginPxFor(2, 1236) == 100);
    CHECK(marginPxFor(3, 1236) > 150);
    CHECK(marginPxFor(3, 1860) > marginPxFor(3, 1236));  // wider screen, wider margin
    CHECK(marginPxFor(9, 1236) == marginPxFor(3, 1236));  // clamped
    CHECK(marginLevelFor(100, 1236) == 2);                // an old per-book setting in pixels
}

TEST_CASE("pdf: trimming the margins makes the page's text larger, and selection still lands on the word") {
    auto pdf = open(DocType::Pdf, "tests/data/pdf/sample.pdf");
    Layout l;
    pdf->setLayout(l);
    const Rect plain = inkBox(pdf->render(1));
    l.trimMargins = true;
    pdf->setLayout(l);
    const Rect trimmed = inkBox(pdf->render(1));
    REQUIRE_FALSE(plain.empty());
    CHECK(trimmed.w * 4 > plain.w * 5);  // > 1.25× (this page: 530 → 689 px)
    CHECK(trimmed.h * 4 > plain.h * 5);
    // "Hamiltonian" through the trimmed mapping: the selection is that word, drawn where selected.
    AnnotationRecord probe;
    probe.key = "PROBE";
    probe.position = R"({"pageIndex":1,"rects":[[184,696,256,714]]})";
    auto boxes = pdf->highlights(1, {probe});
    REQUIRE(boxes.size() == 1);
    const Rect word = boxes[0].rect;
    auto s = pdf->select(1, {word.x + 3, word.y + word.h / 2}, {word.x + word.w - 3, word.y + word.h / 2});
    REQUIRE(s);
    CHECK(s->text == "Hamiltonian");
}

TEST_CASE("epub: two columns show two pages side by side; pages are spreads") {
    auto one = open(DocType::Epub, "tests/data/epub/pride-and-prejudice.epub");
    auto two = open(DocType::Epub, "tests/data/epub/pride-and-prejudice.epub");
    Layout l;
    l.width = 2480;
    l.height = 1759 - 60;
    one->setLayout(l);
    l.columns = 2;
    two->setLayout(l);
    // Two narrow columns hold about what one wide page does (233 vs 254 spreads here).
    CHECK(two->pageCount() * 10 > one->pageCount() * 7);
    CHECK(two->pageCount() * 10 < one->pageCount() * 13);
    const PageImage spread = two->render(10);
    // Ink in both halves.
    PageImage left = spread, right = spread;
    int leftInk = 0, rightInk = 0;
    for (int y = 0; y < spread.height; ++y)
        for (int x = 0; x < spread.width; ++x)
            if (spread.gray[static_cast<size_t>(y) * spread.width + x] < 128) (x < spread.width / 2 ? leftInk : rightInk)++;
    CHECK(leftInk > 5000);
    CHECK(rightInk > 5000);
    // Positions round-trip through spreads.
    const DocPosition pos = two->positionOfPage(10);
    CHECK(two->pageOf(pos) == 10);
    // A word in the right column can be selected.
    std::optional<Selection> s;
    for (int y = 300; y < 1200 && !(s && !s->text.empty()); y += 20) s = two->select(10, {1700, y}, {1900, y});
    REQUIRE(s);
    CHECK_FALSE(s->text.empty());
    for (const auto& r : s->rects) CHECK(r.x >= 2480 / 2 - 20);
}

// ---- in the reader -------------------------------------------------------------------------

#include "docs/render_worker.h"
#include "fake_engine.h"
#include "fake_nav.h"
#include "fixture_library.h"
#include "screens/reader.h"
#include "screens/reader_menus.h"
#include "app/settings_store.h"
#include "store/db.h"
#include "ui/metrics.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <thread>

namespace {

struct ReaderRig {
    ScopedMetrics keep{kPw5};
    Db db{Db::open(":memory:")};
    Library lib{db};
    test::FakeNav nav{lib};
    std::atomic<test::FakeEngine*> engine{nullptr};
    std::unique_ptr<ReaderScreen> reader;
    explicit ReaderRig(DocType type = DocType::Epub, const std::string& savedLayout = "") {
        test::fillFixtureLibrary(lib, 10);
        if (!savedLayout.empty()) lib.setMetaValue("layout:IT000003", savedLayout);
        reader = std::make_unique<ReaderScreen>(*lib.rowFor("IT000003"), "book", type, [this] {
            return std::make_unique<RenderWorker>([this](DocType) {
                auto e = std::make_unique<test::FakeEngine>();
                engine = e.get();
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        }, 6);
        nav.visible = reader.get();
        reader->onShow(nav);
        REQUIRE(waitFor([&] { return reader->ready(); }));
    }
    bool waitFor(const std::function<bool()>& done) {
        for (int i = 0; i < 400 && !done(); ++i) {
            reader->onTick(nav);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return done();
    }
    void openDisplay() {
        reader->onGesture(test::tapAt({618, 700}), nav);
        reader->onGesture(test::tapAt(ReaderMenus::buttonRect(2, reader->menus()->buttonCount()).center()), nav);
    }
    Layout engineLayout() { return engine.load()->layout; }
};

}  // namespace

TEST_CASE("reader: four margin sizes; Extra wide is a share of the page width") {
    ReaderRig rig;
    CHECK(rig.engineLayout().marginPx == 60);  // Normal, as before
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::marginRect(3).center()), rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().marginLevel == 3; }));
    CHECK(rig.engineLayout().marginPx == marginPxFor(3, 1236));
    auto saved = nlohmann::json::parse(rig.lib.metaValue("layout:IT000003"));
    CHECK(saved["marginLevel"] == 3);
}

TEST_CASE("reader: a book's old margin setting in pixels becomes the nearest size") {
    ReaderRig rig(DocType::Epub, R"({"font":"Bookerly","sizePt":9,"marginPx":100,"lineSpacingPct":120})");
    CHECK(rig.engineLayout().marginLevel == 2);
    CHECK(rig.engineLayout().marginPx == 100);
}

TEST_CASE("reader: two columns in landscape by default on a big screen, not on a small one") {
    Metrics pw5Land = kPw5, scribeLand = kScribe;
    std::swap(pw5Land.width, pw5Land.height);
    std::swap(scribeLand.width, scribeLand.height);
    {
        ReaderRig rig;  // PW5
        ScopedMetrics land(pw5Land);
        rig.reader->onResize(rig.nav);
        REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == 1547; }));
        CHECK(rig.engineLayout().columns == 1);
    }
    {
        ReaderRig rig;
        ScopedMetrics land(scribeLand);
        rig.reader->onResize(rig.nav);
        REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == 2379; }));
        CHECK(rig.engineLayout().columns == 2);
        CHECK(rig.engineLayout().marginPx == marginPxFor(1, 2379 / 2));  // margins suit a column
        ScopedMetrics portrait(kScribe);
        rig.reader->onResize(rig.nav);
        REQUIRE(rig.waitFor([&] { return rig.engineLayout().columns == 1; }));
    }
}

TEST_CASE("reader: in landscape the Two columns button switches columns, and the choice is kept") {
    ReaderRig rig;  // PW5: one column by default
    Metrics land = kPw5;
    std::swap(land.width, land.height);
    ScopedMetrics l(land);
    rig.reader->onResize(rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == 1547; }));
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::orientationRect(2).center()), rig.nav);  // Two columns
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().columns == 2; }));
    CHECK(loadSettings(rig.lib, rig.nav.device()).twoColumns == 1);
    rig.reader->onGesture(test::tapAt(ReaderMenus::orientationRect(2).center()), rig.nav);  // off again
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().columns == 1; }));
    CHECK(loadSettings(rig.lib, rig.nav.device()).twoColumns == 0);
}

TEST_CASE("reader: a PDF never gets columns; its Display panel trims page margins instead") {
    ReaderRig rig(DocType::Pdf);
    Metrics turned = kPw5;
    std::swap(turned.width, turned.height);
    {
        ScopedMetrics land(turned);
        rig.reader->onResize(rig.nav);
        REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == 1547; }));
        CHECK(rig.engineLayout().columns == 1);
    }
    rig.reader->onResize(rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == 1236; }));
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(1).center()), rig.nav);  // Trim -> opens editor
    REQUIRE(rig.reader->trimEditing());
    REQUIRE(rig.waitFor([&] { return rig.reader->trimReady(); }));
    rig.reader->onGesture(test::tapAt(ReaderScreen::trimApplyRect().center()), rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().trimMargins; }));
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(0).center()), rig.nav);  // Page
    REQUIRE(rig.waitFor([&] { return !rig.engineLayout().trimMargins; }));
}

TEST_CASE("trim box suggestion: detects ink margins on white, RGB, tinted scan, and blank pages") {
    // 1. Grayscale page with generous white margins and dark content in [0.20..0.80] x [0.15..0.85].
    PageImage img;
    img.width = 400;
    img.height = 500;
    img.gray.assign(static_cast<size_t>(img.width) * img.height, 255);
    for (int y = 75; y < 425; ++y)
        for (int x = 80; x < 320; ++x) img.gray[static_cast<size_t>(y) * img.width + x] = 30;
    const TrimBox g = suggestTrimBox(img);
    CHECK(g.x0 == doctest::Approx(0.185f).epsilon(0.02));
    CHECK(g.x1 == doctest::Approx(0.815f).epsilon(0.02));
    CHECK(g.y0 == doctest::Approx(0.135f).epsilon(0.02));
    CHECK(g.y1 == doctest::Approx(0.865f).epsilon(0.02));

    // 2. Scanned tinted paper (background = 228) with darker text inside [0.25..0.75] x [0.20..0.80].
    PageImage scan;
    scan.width = 400;
    scan.height = 500;
    scan.gray.assign(static_cast<size_t>(scan.width) * scan.height, 228);
    for (int y = 100; y < 400; ++y)
        for (int x = 100; x < 300; ++x) scan.gray[static_cast<size_t>(y) * scan.width + x] = 40;
    const TrimBox s = suggestTrimBox(scan);
    CHECK(s.x0 == doctest::Approx(0.235f).epsilon(0.02));
    CHECK(s.x1 == doctest::Approx(0.765f).epsilon(0.02));
    CHECK(s.y0 == doctest::Approx(0.185f).epsilon(0.02));
    CHECK(s.y1 == doctest::Approx(0.815f).epsilon(0.02));

    // 3. RGB page with content inside a sub-region pageBox.
    PageImage rgb;
    rgb.width = 500;
    rgb.height = 500;
    rgb.rgb.assign(static_cast<size_t>(rgb.width) * rgb.height * 3, 255);
    const Rect pageBox{50, 0, 400, 500};
    for (int y = 100; y < 400; ++y)
        for (int x = 130; x < 370; ++x) {
            const size_t idx = (static_cast<size_t>(y) * rgb.width + x) * 3;
            rgb.rgb[idx] = 20;
            rgb.rgb[idx + 1] = 20;
            rgb.rgb[idx + 2] = 60;
        }
    const TrimBox r = suggestTrimBox(rgb, pageBox);
    CHECK(r.x0 == doctest::Approx(0.185f).epsilon(0.02));
    CHECK(r.x1 == doctest::Approx(0.815f).epsilon(0.02));

    // 4. Blank page falls back cleanly to default [0.06..0.94].
    PageImage blank;
    blank.width = 400;
    blank.height = 500;
    blank.gray.assign(static_cast<size_t>(blank.width) * blank.height, 255);
    const TrimBox b = suggestTrimBox(blank);
    CHECK(b.x0 == doctest::Approx(0.06f));
    CHECK(b.y0 == doctest::Approx(0.06f));
    CHECK(b.x1 == doctest::Approx(0.94f));
    CHECK(b.y1 == doctest::Approx(0.94f));
}

TEST_CASE("pdf: manual trim box scales to chosen crop and masks outside margins cleanly") {
    auto pdf = open(DocType::Pdf, "tests/data/pdf/sample.pdf");
    Layout l;
    pdf->setLayout(l);
    const Rect plain = inkBox(pdf->render(1));
    REQUIRE_FALSE(plain.empty());

    // Crop tightly around the upper-left text region.
    l.trimMargins = true;
    l.trimX0 = 0.10f;
    l.trimY0 = 0.08f;
    l.trimX1 = 0.65f;
    l.trimY1 = 0.55f;
    pdf->setLayout(l);
    const PageImage cropped = pdf->render(1);
    const Rect trimmed = inkBox(cropped);
    REQUIRE_FALSE(trimmed.empty());
    CHECK(trimmed.w > plain.w);
    // Content outside the chosen crop box must be masked white (pageBox matches the trimmed region).
    const Rect pb = pdf->pageBox(1);
    REQUIRE_FALSE(pb.empty());
    CHECK(trimmed.x >= pb.x - 2);
    CHECK(trimmed.y >= pb.y - 2);
    CHECK(trimmed.x + trimmed.w <= pb.x + pb.w + 2);
    CHECK(trimmed.y + trimmed.h <= pb.y + pb.h + 2);
}

TEST_CASE("reader: manual trim editor drags edges, persists per book, and re-opens for adjustment") {
    ReaderRig rig(DocType::Pdf);

    // 1. Open Display -> Trim for the first time: enters interactive trim editor on full preview page.
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(1).center()), rig.nav);
    REQUIRE(rig.reader->trimEditing());
    REQUIRE_FALSE(rig.reader->menusOpen());
    REQUIRE(rig.waitFor([&] { return rig.reader->trimReady(); }));

    // Draw once to verify overlay rendering doesn't crash on PW5 and Scribe.
    {
        Canvas c(kPw5.width, kPw5.height);
        rig.reader->draw(c);
    }

    // 2. Full resets to [0, 0, 1, 1], then drag left & top edges inward with relative deltas.
    rig.reader->onGesture(test::tapAt(ReaderScreen::trimFullRect().center()), rig.nav);
    auto box = rig.reader->trimBoxNormalized();
    CHECK(box[0] == doctest::Approx(0.0f));
    CHECK(box[1] == doctest::Approx(0.0f));
    CHECK(box[2] == doctest::Approx(1.0f));
    CHECK(box[3] == doctest::Approx(1.0f));

    const Rect fullScreen = rig.reader->trimBoxScreenRect();
    const Point leftMid{fullScreen.x + 10, fullScreen.y + fullScreen.h / 2};
    const Point leftMoved{leftMid.x + fullScreen.w / 5, leftMid.y};
    rig.reader->onGesture(Gesture{GestureType::DragStart, leftMid, leftMid}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::DragMove, leftMoved, leftMid}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::DragEnd, leftMoved, leftMid}, rig.nav);

    const Point topMid{fullScreen.x + fullScreen.w / 2, fullScreen.y + 10};
    const Point topMoved{topMid.x, topMid.y + fullScreen.h / 10};
    rig.reader->onGesture(Gesture{GestureType::DragStart, topMid, topMid}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::DragEnd, topMoved, topMid}, rig.nav);

    const auto edited = rig.reader->trimBoxNormalized();
    CHECK(edited[0] == doctest::Approx(0.20f).epsilon(0.02));
    CHECK(edited[1] == doctest::Approx(0.10f).epsilon(0.02));
    CHECK(edited[2] == doctest::Approx(1.00f).epsilon(0.02));
    CHECK(edited[3] == doctest::Approx(1.00f).epsilon(0.02));

    // 3. Apply saves trimMargins + exact crop box per book in library DB.
    rig.reader->onGesture(test::tapAt(ReaderScreen::trimApplyRect().center()), rig.nav);
    CHECK_FALSE(rig.reader->trimEditing());
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().trimMargins && rig.engineLayout().hasTrimBox(); }));
    CHECK(rig.engineLayout().trimX0 == doctest::Approx(edited[0]).epsilon(0.01));
    CHECK(rig.engineLayout().trimY0 == doctest::Approx(edited[1]).epsilon(0.01));

    const auto savedJson = nlohmann::json::parse(rig.lib.metaValue("layout:IT000003"));
    CHECK(savedJson["trimMargins"] == true);
    CHECK(savedJson["trimX0"].get<float>() == doctest::Approx(edited[0]).epsilon(0.01));
    CHECK(savedJson["trimY0"].get<float>() == doctest::Approx(edited[1]).epsilon(0.01));

    // 4. Switching to Page turns trim off while preserving the saved box; tapping Trim restores it in 1 tap.
    rig.openDisplay();
    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(0).center()), rig.nav);
    REQUIRE(rig.waitFor([&] { return !rig.engineLayout().trimMargins; }));
    CHECK(rig.reader->layout().hasTrimBox());

    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(1).center()), rig.nav);
    CHECK_FALSE(rig.reader->trimEditing());  // saved box already exists -> instant restore!
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().trimMargins; }));
    CHECK(rig.engineLayout().trimX0 == doctest::Approx(edited[0]).epsilon(0.01));

    // 5. Tapping Trim again while already active ("Trim · Edit") opens the editor with the saved box;
    // Cancel leaves the saved box untouched.
    rig.reader->onGesture(test::tapAt(ReaderMenus::pdfViewRect(1).center()), rig.nav);
    REQUIRE(rig.reader->trimEditing());
    REQUIRE(rig.waitFor([&] { return rig.reader->trimReady(); }));
    CHECK(rig.reader->trimBoxNormalized()[0] == doctest::Approx(edited[0]).epsilon(0.01));

    rig.reader->onGesture(test::tapAt(ReaderScreen::trimFullRect().center()), rig.nav);
    CHECK(rig.reader->trimBoxNormalized()[0] == doctest::Approx(0.0f));
    rig.reader->onGesture(test::tapAt(ReaderScreen::trimCancelRect().center()), rig.nav);
    CHECK_FALSE(rig.reader->trimEditing());
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().trimMargins; }));
    CHECK(rig.engineLayout().trimX0 == doctest::Approx(edited[0]).epsilon(0.01));

    // 6. Reopening the same book restores the persisted trim box; a different book starts untrimmed.
    ReaderRig reopened(DocType::Pdf, rig.lib.metaValue("layout:IT000003"));
    CHECK(reopened.engineLayout().trimMargins);
    CHECK(reopened.engineLayout().trimX0 == doctest::Approx(edited[0]).epsilon(0.01));
    CHECK(reopened.engineLayout().trimY0 == doctest::Approx(edited[1]).epsilon(0.01));

    ReaderRig otherBook(DocType::Pdf);
    CHECK_FALSE(otherBook.engineLayout().trimMargins);
    CHECK_FALSE(otherBook.engineLayout().hasTrimBox());
}

TEST_CASE("reader: Hide bottom bar expands pageArea, shows floating Back pill, and exposes Scratch in menus") {
    ReaderRig rig(DocType::Pdf);
    ScopedMetrics scribe(kScribe);  // 1860 x 2379: scribble controls available on PDF
    rig.reader->onResize(rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().width == kScribe.width && rig.engineLayout().height == kScribe.height - 60; }));
    CHECK_FALSE(rig.reader->hideFooter());
    CHECK(rig.reader->footerVisible());
    CHECK(rig.reader->activePageArea() == Rect{0, 0, kScribe.width, kScribe.height - 60});

    // 1. Toggle Hide bottom bar in Settings -> Display and verify persistence.
    SettingsScreen settings(Config{}, nullptr);
    settings.onShow(rig.nav);
    settings.onGesture(test::tapAt(settings.tabRect(1).center()), rig.nav);  // Display tab
    REQUIRE(settings.activeTab() == SettingsScreen::Tab::Display);
    {
        Canvas c(kScribe.width, kScribe.height);
        settings.draw(c);
    }
    settings.onGesture(test::tapAt(settings.hideFooterToggleRect().center()), rig.nav);
    CHECK(loadSettings(rig.lib, rig.nav.device()).hideFooter);
    CHECK_FALSE(loadSettings(rig.lib, rig.nav.device()).fullscreenReading);

    // 2. Returning to ReaderScreen expands activePageArea and engine layout to full window height.
    rig.reader->onShow(rig.nav);
    CHECK(rig.reader->hideFooter());
    CHECK_FALSE(rig.reader->footerVisible());
    CHECK(rig.reader->activePageArea() == Rect{0, 0, kScribe.width, kScribe.height});
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().height == kScribe.height; }));

    // 3. After a jump, floating Back pill appears and tapping it jumps back cleanly.
    rig.reader->turnTo(5);
    REQUIRE(rig.waitFor([&] { return rig.reader->page() == 5 && !rig.reader->turning(); }));
    CHECK(rig.reader->backPillShown());
    {
        Canvas c(kScribe.width, kScribe.height);
        rig.reader->draw(c);
    }
    rig.reader->onGesture(test::tapAt(ReaderScreen::backPillRect().center()), rig.nav);
    REQUIRE(rig.waitFor([&] { return rig.reader->page() == 0 && !rig.reader->turning(); }));
    CHECK_FALSE(rig.reader->backPillShown());

    // 4. Reader menus expose the Scratchpad icon in the top bar; tapping it opens Scratchpad.
    rig.reader->onGesture(test::tapAt({kScribe.width / 2, kScribe.height / 2}), rig.nav);
    REQUIRE(rig.reader->menusOpen());
    const Rect scratchIcon = rig.reader->menus()->scratchIconRect();
    REQUIRE_FALSE(scratchIcon.empty());
    {
        Canvas c(kScribe.width, kScribe.height);
        rig.reader->draw(c);
    }
    rig.reader->onGesture(test::tapAt(scratchIcon.center()), rig.nav);
    CHECK_FALSE(rig.reader->menusOpen());
    CHECK(rig.reader->scribbleOpen());

    // 5. Turning Hide bottom bar back off (even with Fullscreen reading on) restores H - 60 height.
    AppSettings st = loadSettings(rig.lib, rig.nav.device());
    st.fullscreenReading = true;
    st.hideFooter = false;
    saveSettings(rig.lib, rig.nav.device(), st);
    rig.reader->onShow(rig.nav);
    CHECK(rig.reader->footerVisible());
    REQUIRE(rig.waitFor([&] { return rig.engineLayout().height == kScribe.height - 60; }));
}
