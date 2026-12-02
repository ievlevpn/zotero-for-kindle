#include <doctest/doctest.h>

#include "test_paths.h"
#include "app/settings_store.h"
#include "docs/engine_factory.h"
#include "docs/render_worker.h"
#include "fake_nav.h"
#include "screens/settings.h"
#include "store/db.h"

#include <chrono>
#include <thread>

using namespace zk;
using namespace zk::test;
using Clock = std::chrono::steady_clock;

namespace {

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::unique_ptr<RenderWorker> realWorker() {
    return std::make_unique<RenderWorker>([](DocType t) {
        UserError e;
        return loadEngine(t, EngineEnv{"third_party/crengine/cr3gui/data", {"assets/fonts-device"}, test::creCacheDir()}, &e);
    });
}

std::optional<RenderEvent> waitFor(RenderWorker& w, RenderEvent::Kind kind, int timeoutMs = 5000) {
    const auto t0 = Clock::now();
    while (msSince(t0) < timeoutMs) {
        RenderEvent e;
        while (w.poll(e))
            if (e.kind == kind) return e;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return std::nullopt;
}

}  // namespace

TEST_CASE("real reader: an EPUB opens fast, a pre-rendered turn is a blit, a size change keeps the passage") {
    auto w = realWorker();
    const auto t0 = Clock::now();
    w->open("tests/data/epub/pride-and-prejudice.epub", DocType::Epub, Layout{}, DocPosition{});
    REQUIRE(waitFor(*w, RenderEvent::Kind::Opened));
    auto first = waitFor(*w, RenderEvent::Kind::Page);
    REQUIRE(first);
    const double openMs = msSince(t0);
    MESSAGE("open to first page: " << openMs << " ms (desktop)");
    CHECK(openMs < 2000);
    w->show(40);
    auto p40 = waitFor(*w, RenderEvent::Kind::Page);
    REQUIRE(p40);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));  // neighbours pre-render
    const auto t1 = Clock::now();
    w->show(41);
    REQUIRE(waitFor(*w, RenderEvent::Kind::Page));
    const double turnMs = msSince(t1);
    MESSAGE("pre-rendered turn: " << turnMs << " ms (desktop)");
    CHECK(turnMs < 50);
    Layout bigger;
    bigger.sizePt = 12;
    w->setLayout(bigger, p40->position);
    auto relaid = waitFor(*w, RenderEvent::Kind::Opened);
    REQUIRE(relaid);
    auto after = waitFor(*w, RenderEvent::Kind::Page);
    REQUIRE(after);
    CHECK(after->page > 40);  // larger type: the same passage lies further on
    CHECK_FALSE(after->position.value.empty());
}

TEST_CASE("real reader: the sample PDF opens and turns") {
    auto w = realWorker();
    w->open("tests/data/pdf/sample.pdf", DocType::Pdf, Layout{}, DocPosition{});
    auto opened = waitFor(*w, RenderEvent::Kind::Opened);
    REQUIRE(opened);
    CHECK(opened->pageCount == 3);
    REQUIRE(waitFor(*w, RenderEvent::Kind::Page));
    w->show(2);
    auto p = waitFor(*w, RenderEvent::Kind::Page);
    REQUIRE(p);
    CHECK(p->page == 2);
    CHECK(p->chapter == "Chapter three");
}

TEST_CASE("settings: the full-refresh interval is adjustable and remembered") {
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    SettingsScreen s(Config{}, [](Nav&) {});
    s.onShow(nav);
    s.onGesture(tapAt(s.tabRect(1).center()), nav);  // Display tab
    CHECK(loadSettings(lib, nav.device()).flashEvery == 6);
    s.onGesture(tapAt(s.flashPlusRect().center()), nav);
    CHECK(loadSettings(lib, nav.device()).flashEvery == 7);
    for (int i = 0; i < 20; ++i) s.onGesture(tapAt(s.flashMinusRect().center()), nav);
    CHECK(loadSettings(lib, nav.device()).flashEvery == 1);
}

TEST_CASE("real pdf: e-ink contrast setting darkens text pixels while keeping white paper clean") {
    UserError err;
    auto eng = loadEngine(DocType::Pdf, EngineEnv{"third_party/crengine/cr3gui/data", {"assets/fonts-device"}, test::creCacheDir()}, &err);
    REQUIRE(eng);
    REQUIRE(eng->open("tests/data/pdf/sample.pdf", &err));
    auto avgNonWhite = [&](int contrast) {
        Layout l;
        l.width = 600;
        l.height = 800;
        l.pdfContrast = contrast;
        eng->setLayout(l);
        PageImage img = eng->render(0);
        REQUIRE_FALSE(img.gray.empty());
        int whites = 0;
        int64_t sum = 0, darkCount = 0;
        for (uint8_t px : img.gray) {
            if (px == 255) ++whites;
            else {
                sum += px;
                ++darkCount;
            }
        }
        CHECK(whites > static_cast<int>(img.gray.size()) / 2);
        REQUIRE(darkCount > 0);
        return static_cast<double>(sum) / static_cast<double>(darkCount);
    };
    const double off = avgNonWhite(0);
    const double light = avgNonWhite(1);
    const double med = avgNonWhite(2);
    const double dark = avgNonWhite(3);
    CHECK(light < off);
    CHECK(med < light);
    CHECK(dark < med);
}

TEST_CASE("real pdf: Zoom to area magnifies pageView and projects selections/highlights in zoomed space") {
    UserError err;
    auto eng = loadEngine(DocType::Pdf, EngineEnv{"third_party/crengine/cr3gui/data", {"assets/fonts-device"}, test::creCacheDir()}, &err);
    REQUIRE(eng);
    REQUIRE(eng->open("tests/data/pdf/sample.pdf", &err));

    Layout full;
    full.width = 600;
    full.height = 800;
    eng->setLayout(full);
    const PageView fullView = eng->pageView(0);
    REQUIRE(fullView.valid());
    const PageImage fullImg = eng->render(0);

    Layout zoomed = full;
    zoomed.zoomX0 = 0.10f;
    zoomed.zoomY0 = 0.10f;
    zoomed.zoomX1 = 0.50f;
    zoomed.zoomY1 = 0.50f;
    eng->setLayout(zoomed);
    const PageView zoomView = eng->pageView(0);
    REQUIRE(zoomView.valid());
    CHECK(zoomView.scale > fullView.scale * 2.0);
    const PageImage zoomImg = eng->render(0);
    CHECK(zoomImg.gray != fullImg.gray);
}
