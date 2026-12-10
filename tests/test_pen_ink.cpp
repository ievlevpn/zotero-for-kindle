// Handwriting with the Scribe's pen: strokes on a PDF page become one Zotero ink annotation.

#include <doctest/doctest.h>

#include "app/app.h"
#include "docs/engine_factory.h"
#include "docs/render_worker.h"
#include "fake_display.h"
#include "fake_engine.h"
#include "fake_nav.h"
#include "fake_sync.h"
#include "fixture_library.h"
#include "screens/reader.h"
#include "screens/reader_menus.h"
#include "store/db.h"
#include "ui/canvas.h"
#include "ui/metrics.h"
#include "ui/widgets.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <set>
#include <thread>

using namespace zk;
using namespace zk::test;

namespace {

PenEvent pen(PenEvent::Type type, Point p, bool eraser = false) {
    PenEvent e;
    e.type = type;
    e.pos = p;
    e.eraser = eraser;
    return e;
}

struct InkRig {
    Db db{Db::open(":memory:")};
    Library lib{db};
    FakeNav nav{lib};
    ItemRow row;
    std::unique_ptr<ReaderScreen> reader;
    explicit InkRig(DocType type = DocType::Pdf, int renderDelayMs = 0) {
        fillFixtureLibrary(lib, 10);
        row = *lib.rowFor("IT000003");
        reader = std::make_unique<ReaderScreen>(row, "book.pdf", type, [renderDelayMs] {
            return std::make_unique<RenderWorker>([renderDelayMs](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->delayMs = renderDelayMs;
                return e;
            });
        }, 6);
        nav.visible = reader.get();
        reader->onShow(nav);
        REQUIRE(settle([&] { return reader->ready(); }));
    }
    bool settle(const std::function<bool()>& done) {
        for (int i = 0; i < 400; ++i) {
            reader->onTick(nav);
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    void stroke(std::initializer_list<Point> pts, bool eraser = false) {
        auto it = pts.begin();
        reader->onPen(pen(PenEvent::Type::Near, *it, eraser), nav);
        reader->onPen(pen(PenEvent::Type::Down, *it, eraser), nav);
        for (++it; it != pts.end(); ++it) reader->onPen(pen(PenEvent::Type::Move, *it, eraser), nav);
        reader->onPen(pen(PenEvent::Type::Up, *(pts.end() - 1), eraser), nav);
    }
    std::vector<AnnotationRecord> inks() {
        std::vector<AnnotationRecord> out;
        for (auto& a : lib.annotationsFor(row.attachmentKey))
            if (a.type == "ink") out.push_back(a);
        return out;
    }
};

}  // namespace

TEST_CASE("pen ink: strokes show at once, then become one ink annotation after a pause") {
    InkRig rig;
    rig.stroke({{300, 400}, {340, 410}, {380, 430}});
    rig.stroke({{300, 500}, {400, 500}});
    // Each sample is painted and shown right away (fast waveform), not via a full redraw.
    REQUIRE(rig.nav.painted.size() >= 4);
    for (const auto& p : rig.nav.painted) CHECK(p.waveform == Waveform::Ink);
    CHECK(rig.reader->pendingInkStrokes() == 2);

    // Not yet: the hand may still be writing.
    rig.nav.now += ReaderScreen::kInkCommitMs - 100;
    rig.reader->onTick(rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 2);

    rig.nav.now += 200;
    REQUIRE(rig.settle([&] { return !rig.inks().empty(); }));
    auto inks = rig.inks();
    REQUIRE(inks.size() == 1);
    CHECK(inks[0].color == "#000000");
    CHECK(inks[0].pageLabel == "0");
    const auto pos = nlohmann::json::parse(inks[0].position);
    REQUIRE(pos["paths"].size() == 2);
    CHECK(pos["paths"][0].size() == 6);
    CHECK(rig.nav.syncFake.pushes >= 1);
    CHECK(rig.reader->pendingInkStrokes() == 0);
    // The page comes back with it as an ink box.
    REQUIRE(rig.settle([&] {
        for (const auto& b : rig.reader->highlights())
            if (b.kind == HighlightBox::Kind::Ink) return true;
        return false;
    }));
}

TEST_CASE("pen ink: a page turn sends the strokes at once") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 430}});
    rig.reader->onGesture(tapAt({1100, 700}), rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 0);
    REQUIRE(rig.settle([&] { return !rig.inks().empty() && rig.reader->page() == 1; }));
    CHECK(rig.inks()[0].pageLabel == "0");  // the page it was written on
}

TEST_CASE("pen ink: the eraser end deletes the ink it crosses, and only that") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 400}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    rig.stroke({{300, 900}, {380, 900}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 2; }));
    REQUIRE(rig.settle([&] {
        int n = 0;
        for (const auto& b : rig.reader->highlights()) n += b.kind == HighlightBox::Kind::Ink;
        return n == 2;
    }));
    rig.stroke({{340, 380}, {340, 420}}, /*eraser*/ true);
    auto left = rig.inks();
    REQUIRE(left.size() == 1);
    CHECK(nlohmann::json::parse(left[0].position)["paths"][0][1] == 900);
}

TEST_CASE("pen ink: in an EPUB the pen is a finger and draws nothing") {
    InkRig rig(DocType::Epub);
    CHECK_FALSE(rig.reader->onPen(pen(PenEvent::Type::Down, {300, 400}), rig.nav));
    rig.stroke({{300, 400}, {380, 430}});
    CHECK(rig.nav.painted.empty());
    CHECK(rig.reader->pendingInkStrokes() == 0);
    CHECK(rig.nav.toasts.empty());
}

TEST_CASE("pen ink: a PDF ink position round-trips to the same device points") {
    UserError err;
    auto pdf = loadEngine(DocType::Pdf, EngineEnv{}, &err);
    REQUIRE(pdf);
    REQUIRE(pdf->open("tests/data/pdf/sample.pdf", &err));
    const std::vector<std::vector<Point>> drawn{{{200, 300}, {260, 320}, {330, 300}}, {{500, 900}, {520, 940}}};
    auto placed = pdf->inkPosition(1, drawn, 4);
    REQUIRE(placed);
    CHECK(placed->sortIndex.rfind("00001|000000|", 0) == 0);
    AnnotationRecord a;
    a.key = "INKRT001";
    a.type = "ink";
    a.color = "#000000";
    a.position = placed->position;
    auto boxes = pdf->highlights(1, {a});
    REQUIRE(boxes.size() == 1);
    REQUIRE(boxes[0].paths.size() == drawn.size());
    for (size_t i = 0; i < drawn.size(); ++i) {
        REQUIRE(boxes[0].paths[i].size() == drawn[i].size());
        for (size_t j = 0; j < drawn[i].size(); ++j) {
            CHECK(std::abs(boxes[0].paths[i][j].x - drawn[i][j].x) <= 1);
            CHECK(std::abs(boxes[0].paths[i][j].y - drawn[i][j].y) <= 1);
        }
    }
    // Zotero's fields: the page and a width in PDF points.
    const auto pos = nlohmann::json::parse(placed->position);
    CHECK(pos["pageIndex"] == 1);
    CHECK(pos["width"].get<double>() > 0);
    CHECK(pos["width"].get<double>() < 4);
}

namespace {

class NoKeyboard : public Keyboard {
public:
    void show() override {}
    void hide() override {}
    Rect bounds() const override { return {}; }
};

struct TouchCounter : Screen {
    int gestures = 0, pens = 0;
    void draw(Canvas&) override {}
    void onGesture(const Gesture&, Nav&) override { ++gestures; }
    bool onPen(const PenEvent&, Nav&) override {
        ++pens;
        return false;
    }
};

}  // namespace

TEST_CASE("pen ink: the palm is ignored while the pen is near and shortly after") {
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    auto s = std::make_unique<TouchCounter>();
    TouchCounter* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            app.step(0);
            now += 70;
        }
    };

    display.pen(PenEvent::Type::Near, {600, 700}, now);
    display.tap({200, 900}, now + 10);  // the palm
    run(10);
    CHECK(screen->pens == 1);
    CHECK(screen->gestures == 0);

    display.pen(PenEvent::Type::Leave, {600, 700}, now);
    display.tap({200, 900}, now + 100);  // still the palm, lifting with the pen
    run(10);
    CHECK(screen->gestures == 0);

    display.tap({200, 900}, now + App::kPalmMs + 10);  // a finger, later
    run(10);
    CHECK(screen->gestures == 1);
}

namespace {

struct Scribbler : Screen {
    void draw(Canvas&) override {}
    void onGesture(const Gesture&, Nav&) override {}
    bool onPen(const PenEvent& p, Nav& nav) override {
        nav.paintNow({p.pos.x, p.pos.y, 8, 8}, Waveform::Ink, [](cairo_t*) {});
        return true;
    }
};

}  // namespace

TEST_CASE("pen ink: many samples in one frame reach the screen as one fast update") {
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    app.setRoot(0, std::make_unique<Scribbler>());
    app.start();
    display.presents.clear();
    for (int i = 0; i < 40; ++i) display.pen(PenEvent::Type::Move, {300 + i * 3, 400}, now);
    // FakeDisplay hands out one event per poll: run the whole batch within one frame.
    for (int i = 0; i < 40; ++i) app.step(0);
    int fast = 0;
    Rect shown;
    for (const auto& p : display.presents)
        if (p.waveform == Waveform::Ink) ++fast, shown = shown.united(p.rect);
    CHECK(fast == 1);  // the first sample at once; the rest wait for the next frame
    now += App::kInkFrameMs;
    app.step(0);
    fast = 0;
    for (const auto& p : display.presents)
        if (p.waveform == Waveform::Ink) ++fast, shown = shown.united(p.rect);
    CHECK(fast == 2);
    CHECK(shown.contains({300, 400}));
    CHECK(shown.contains({300 + 39 * 3, 400}));

    // Pen lift flushes any buffered tail immediately (no cross-stroke bounding box merge).
    display.presents.clear();
    display.pen(PenEvent::Type::Down, {100, 200}, now);
    app.step(0);
    display.pen(PenEvent::Type::Move, {120, 200}, now);
    app.step(0);
    const size_t beforeUp = display.presents.size();
    display.pen(PenEvent::Type::Up, {120, 200}, now);
    app.step(0);
    CHECK(display.presents.size() > beforeUp);
    CHECK(display.presents.back().waveform == Waveform::Ink);
}

TEST_CASE("pen ink: with the system's wet ink the reader turns it on, draws no line of its own, still saves") {
    InkRig rig;
    rig.nav.hasSystemInk = true;
    rig.reader->onTick(rig.nav);
    CHECK(rig.nav.systemInkOn);
    rig.stroke({{300, 400}, {340, 410}, {380, 430}});
    CHECK(rig.nav.painted.empty());
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    // The menus are drawn over the page: the system must not ink over them.
    rig.reader->onGesture(tapAt({618, 700}), rig.nav);
    REQUIRE(rig.reader->menusOpen());
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.nav.systemInkOn);
}

TEST_CASE("pen ink: the system's wet ink pauses while the eraser end is near") {
    InkRig rig;
    rig.nav.hasSystemInk = true;
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.nav.systemInkOn);
    rig.reader->onPen(pen(PenEvent::Type::Near, {300, 400}, /*eraser*/ true), rig.nav);
    CHECK_FALSE(rig.nav.systemInkOn);
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.nav.systemInkOn);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {300, 400}, true), rig.nav);
    CHECK(rig.nav.systemInkOn);
}

TEST_CASE("reader: a sync that deleted an annotation elsewhere takes it off the open page; an empty one repaints nothing") {
    InkRig rig;
    AnnotationRecord a;
    a.key = "SYNCDEL1";
    a.parentKey = rig.row.attachmentKey;
    a.type = "highlight";
    a.color = "#ffd400";
    a.pageLabel = "0";
    a.position = R"({"fake":0})";
    rig.lib.upsertAnnotation(a);
    SyncEvent done;
    done.kind = SyncEvent::Kind::SyncFinished;
    rig.reader->onSyncEvent(done, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->highlights().size() == 1; }));

    // Nothing changed: no new page from the worker, no repaint.
    rig.settle([] { return false; });  // let the worker go quiet
    rig.nav.damages.clear();
    rig.reader->onSyncEvent(done, rig.nav);
    for (int i = 0; i < 40; ++i) {
        rig.reader->onTick(rig.nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.nav.damages.empty());

    // Deleted in Zotero on the computer: the sync removes it from the library.
    rig.lib.deleteAnnotation("SYNCDEL1");
    rig.reader->onSyncEvent(done, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->highlights().empty(); }));
}

TEST_CASE("pen ink: a pen stroke the screen doesn't write with is a tap") {
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    auto s = std::make_unique<TouchCounter>();
    TouchCounter* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    display.pen(PenEvent::Type::Near, {600, 700}, now);
    display.pen(PenEvent::Type::Down, {600, 700}, now + 10);
    display.pen(PenEvent::Type::Up, {600, 700}, now + 80);
    for (int i = 0; i < 6; ++i) {
        app.step(0);
        now += 70;
    }
    CHECK(screen->gestures == 1);
}

TEST_CASE("pen ink: set to tap, or with the side button held, the pen is a finger; the choice is kept") {
    InkRig rig;
    rig.nav.hasSystemInk = true;
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.nav.systemInkOn);

    PenEvent b = pen(PenEvent::Type::Down, {300, 400});
    b.button = true;  // side button: this stroke taps
    CHECK_FALSE(rig.reader->onPen(b, rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Up, {300, 400}), rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 0);

    rig.reader->setPenWrites(false, rig.nav);
    CHECK_FALSE(rig.nav.systemInkOn);  // no wet ink while the pen taps
    CHECK_FALSE(rig.reader->onPen(pen(PenEvent::Type::Down, {300, 400}), rig.nav));

    // Another book opens with the same choice.
    auto other = std::make_unique<ReaderScreen>(rig.row, "book.pdf", DocType::Pdf, [] {
        return std::make_unique<RenderWorker>([](DocType) { return std::make_unique<FakeEngine>(); });
    }, 6);
    other->onShow(rig.nav);
    CHECK_FALSE(other->penWrites());
    other->setPenWrites(true, rig.nav);
    CHECK(other->penWrites());
}

TEST_CASE("notes: an ink annotation's card shows its strokes") {
    AnnotationRecord a;
    a.key = "INKCARD1";
    a.type = "ink";
    a.color = "#000000";
    a.pageLabel = "7";
    a.position = R"({"pageIndex":6,"width":2,"paths":[[100,700,200,650,300,700],[100,600,300,600]]})";
    Canvas c(1236, kNoteRowH);
    drawNoteRow(c.cr(), {0, 0, 1236, kNoteRowH}, a);
    cairo_surface_flush(c.surface());
    const unsigned char* data = cairo_image_surface_get_data(c.surface());
    const int stride = cairo_image_surface_get_stride(c.surface());
    int ink = 0;  // dark pixels where the text would go (right of the shade bar, left of the page label)
    for (int y = 10; y < kNoteRowH - 10; ++y)
        for (int x = 40; x < 1000; ++x) ink += (data[y * stride + 4 * x] < 80);
    CHECK(ink > 200);
}

TEST_CASE("pen ink: in writing mode, a quick pen touch anywhere on the page is ink, never a tap") {
    InkRig rig;
    // Middle of the page: stays a dot of ink, does not open menus.
    rig.stroke({{618, 700}});
    CHECK_FALSE(rig.reader->menusOpen());
    CHECK(rig.reader->pendingInkStrokes() == 1);

    // Right margin: stays ink, does not turn the page.
    rig.stroke({{1150, 700}});
    CHECK(rig.reader->page() == 0);
    CHECK(rig.reader->pendingInkStrokes() == 2);

    // Writing, then a dot: both ink.
    rig.stroke({{300, 400}, {380, 430}});
    rig.stroke({{390, 380}});
    CHECK(rig.reader->pendingInkStrokes() == 4);
    CHECK_FALSE(rig.reader->menusOpen());
}

// --- Review fixes (PR #1) ------------------------------------------------------------------

TEST_CASE("pen ink: closing the book right after writing still saves the handwriting") {
    InkRig rig(DocType::Pdf, 150);  // a slow page render keeps the worker busy
    rig.stroke({{300, 400}, {380, 430}});
    rig.reader->onGesture(tapAt({1100, 700}), rig.nav);  // a turn: the worker renders, the ink waits
    rig.reader->onClose(rig.nav);                         // Back, or the app closing
    CHECK(rig.inks().size() == 1);
}

TEST_CASE("pen ink: erasing ink right after it was saved deletes it") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 400}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    // The page hasn't come back with the annotation yet: the eraser finds it all the same.
    rig.stroke({{340, 380}, {340, 420}}, /*eraser*/ true);
    CHECK(rig.inks().empty());
}

TEST_CASE("pen ink: the eraser takes one stroke out of an annotation, not the whole of it") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 400}});
    rig.stroke({{300, 900}, {380, 900}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    rig.stroke({{340, 380}, {340, 420}}, /*eraser*/ true);
    auto left = rig.inks();
    REQUIRE(left.size() == 1);
    const auto paths = nlohmann::json::parse(left[0].position)["paths"];
    REQUIRE(paths.size() == 1);
    CHECK(paths[0][1] == 900);
    CHECK(left[0].dirty);
}

TEST_CASE("pen ink: handwriting with a comment isn't erased away; Notes deletes it") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 400}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    AnnotationRecord a = rig.inks()[0];
    a.comment = "see chapter 2";
    rig.lib.editAnnotation(a);
    rig.stroke({{340, 380}, {340, 420}}, /*eraser*/ true);
    CHECK(rig.inks().size() == 1);
    REQUIRE_FALSE(rig.nav.toasts.empty());
    CHECK(rig.nav.toasts.back() == "This handwriting has a comment or tags: delete it in Notes.");
}

TEST_CASE("pen ink: steady writing is cut into annotations of at most kMaxInkStrokes strokes") {
    InkRig rig;
    for (size_t i = 0; i < ReaderScreen::kMaxInkStrokes; ++i) {
        const int y = 300 + static_cast<int>(i) * 20;
        rig.stroke({{300, y}, {360, y}});
        rig.nav.now += 200;  // no pause long enough to save
    }
    CHECK(rig.reader->pendingInkStrokes() == 0);
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
}

TEST_CASE("pen ink: wet ink stays on in landscape") {
    InkRig rig;
    rig.nav.hasSystemInk = true;
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.nav.systemInkOn);
    ScopedMetrics turned(Metrics{2480, 1759, {0, 101}, 300, "Scribe"});  // the window turned
    rig.reader->onResize(rig.nav);
    // Off while the book is laid out again for the turned window, back on once the page is there.
    CHECK(rig.settle([&] { return rig.nav.systemInkOn; }));
}

TEST_CASE("pen ink: a lost Leave doesn't block touch for good; the background resets the pen") {
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    auto s = std::make_unique<TouchCounter>();
    TouchCounter* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            app.step(0);
            now += 70;
        }
    };
    display.pen(PenEvent::Type::Near, {600, 700}, now);  // ... and its Leave is lost
    run(2);
    now += App::kPenStaleMs + 10;
    display.tap({200, 900}, now);
    run(6);
    CHECK(screen->gestures == 1);

    display.pen(PenEvent::Type::Near, {600, 700}, now);
    run(2);
    display.lifecycle(InputEvent::Kind::Background);
    display.lifecycle(InputEvent::Kind::Foreground);
    run(3);
    display.tap({200, 900}, now);
    run(6);
    CHECK(screen->gestures == 2);
}

TEST_CASE("pen ink: PDF ink lands where it was drawn on a rotated page, and up is up") {
    UserError err;
    for (const char* file : {"tests/data/pdf/sample.pdf", "tests/data/pdf/rotated.pdf"}) {
        CAPTURE(file);
        auto pdf = loadEngine(DocType::Pdf, EngineEnv{}, &err);
        REQUIRE(pdf);
        REQUIRE(pdf->open(file, &err));
        const std::vector<std::vector<Point>> drawn{{{300, 120}, {360, 140}}, {{300, 1300}, {360, 1320}}};
        auto placed = pdf->inkPosition(0, drawn, 4);
        REQUIRE(placed);
        AnnotationRecord a;
        a.key = "INKROT01";
        a.type = "ink";
        a.color = "#000000";
        a.position = placed->position;
        auto boxes = pdf->highlights(0, {a});
        REQUIRE(boxes.size() == 1);
        REQUIRE(boxes[0].paths.size() == 2);
        for (size_t i = 0; i < 2; ++i)
            for (size_t j = 0; j < 2; ++j) {
                CHECK(std::abs(boxes[0].paths[i][j].x - drawn[i][j].x) <= 1);
                CHECK(std::abs(boxes[0].paths[i][j].y - drawn[i][j].y) <= 1);
            }
        if (std::string(file).find("sample") != std::string::npos) {
            // An upright page: the stroke near the top of the screen is higher in PDF space (y up).
            const auto pos = nlohmann::json::parse(placed->position);
            CHECK(pos["paths"][0][1].get<double>() > pos["paths"][1][1].get<double>());
        }
    }
}

TEST_CASE("pen ink fix: a failed pause is retried whatever screen is showing") {
    // Pen PR review I2: only the reader asked again, so wet ink could stay on over Notes or Home.
    struct Writer : Screen {
        void draw(Canvas&) override {}
        void onGesture(const Gesture&, Nav&) override {}
        void onTick(Nav& nav) override { nav.setSystemInk(true); }
        bool wantsSystemInk() const override { return true; }
    };
    struct Plain : Screen {
        void draw(Canvas&) override {}
        void onGesture(const Gesture&, Nav&) override {}
    };
    FakeDisplay display;
    display.hasInk = true;
    FakeSync sync;
    FakeKeyboard keyboard;
    Db db = Db::open(":memory:");
    Library lib(db);
    App app(display, lib, sync, keyboard, [] { return int64_t{0}; });
    app.setRoot(0, std::make_unique<Writer>());
    for (int i = 1; i < 4; ++i) app.setRoot(i, std::make_unique<Plain>());
    app.start();
    app.step(0);
    REQUIRE(display.inkOn);
    display.failInk = true;
    app.push(std::make_unique<Plain>());  // the pause fails
    app.step(0);
    CHECK(display.inkOn);
    display.failInk = false;
    app.step(0);  // asked again
    CHECK_FALSE(display.inkOn);
}

TEST_CASE("pen ink fix: closing the book waits for handwriting once, not twice") {
    // Pen PR review I3: Back flushed, then the reader's close flushed again (up to twice the wait).
    InkRig rig(DocType::Pdf, 2000);  // a slow page render holds the ink request up
    rig.reader->onTick(rig.nav);
    rig.stroke({{300, 400}, {340, 410}, {380, 430}});
    rig.reader->turnTo(5);  // a render the ink waits behind
    rig.reader->flushInk(rig.nav, 100);  // gives up
    const auto t0 = std::chrono::steady_clock::now();
    rig.reader->flushInk(rig.nav);  // the close: no second wait
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200));
}

TEST_CASE("pen ink fix: handwriting the close gave up on is said to be lost, once") {
    // Final wave: only areas and notes were told; lost handwriting was just logged.
    InkRig rig(DocType::Pdf, 2000);
    rig.reader->onTick(rig.nav);
    rig.stroke({{300, 400}, {340, 410}, {380, 430}});
    rig.reader->turnTo(5);
    rig.reader->flushInk(rig.nav, 100);  // gives up
    rig.reader->flushInk(rig.nav);       // the close's second flush
    int told = 0;
    for (const auto& t : rig.nav.toasts) told += t == "Some handwriting couldn't be saved.";
    CHECK(told == 1);
}

TEST_CASE("pen ink fix: a pen resting on the glass keeps blocking the palm") {
    // Pen PR review I5: a still pen sends nothing, and "near" lapsed after 2 s.
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    struct Writing : TouchCounter {  // takes the pen: only the palm's touches could count
        bool onPen(const PenEvent&, Nav&) override { return true; }
    };
    auto s = std::make_unique<Writing>();
    Writing* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            app.step(0);
            now += 70;
        }
    };
    display.pen(PenEvent::Type::Near, {600, 700}, now);
    display.pen(PenEvent::Type::Down, {600, 700}, now);  // resting mid-word
    run(2);
    now += 5000;
    display.tap({200, 900}, now);  // the palm
    run(6);
    CHECK(screen->gestures == 0);
    display.pen(PenEvent::Type::Up, {600, 700}, now);  // lifted, hovering still
    run(2);
    now += 5000;
    display.tap({200, 900}, now);
    run(6);
    CHECK(screen->gestures == 0);
}

namespace {

class ShownKeyboard : public Keyboard {
public:
    void show() override {}
    void hide() override {}
    Rect bounds() const override { return {0, 980, 1236, 567}; }
};

}  // namespace

TEST_CASE("pen ink: a pen tap on the system keyboard isn't the screen's (a note being typed stays open)") {
    FakeDisplay display;
    FakeSync sync;
    ShownKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    auto s = std::make_unique<TouchCounter>();
    TouchCounter* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    auto run = [&] {
        for (int i = 0; i < 6; ++i) {
            app.step(0);
            now += 70;
        }
    };
    display.pen(PenEvent::Type::Down, {600, 1200}, now);  // on a key
    display.pen(PenEvent::Type::Up, {600, 1200}, now + 80);
    run();
    CHECK(screen->pens == 0);
    CHECK(screen->gestures == 0);
    display.pen(PenEvent::Type::Down, {600, 500}, now);  // above the keyboard: the screen's again
    display.pen(PenEvent::Type::Up, {600, 500}, now + 80);
    run();
    CHECK(screen->gestures == 1);
}

TEST_CASE("pen ink: a hand put down before the pen came near is a palm (no tap, no swipe)") {
    FakeDisplay display;
    FakeSync sync;
    NoKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 1000;
    App app{display, lib, sync, keyboard, [&] { return now; }};
    auto s = std::make_unique<TouchCounter>();
    TouchCounter* screen = s.get();
    app.setRoot(0, std::move(s));
    app.start();
    auto run = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            app.step(0);
            now += 20;
        }
    };
    display.touch(TouchEvent::Type::Down, {300, 1200}, now);  // the hand lands first
    run(3);
    display.pen(PenEvent::Type::Near, {600, 700}, now);       // then the pen comes near
    run(2);
    display.touch(TouchEvent::Type::Move, {420, 1210}, now);  // the hand slides (a swipe's start)
    display.touch(TouchEvent::Type::Up, {520, 1220}, now + 10);
    run(4);
    CHECK(screen->gestures == 0);
    display.pen(PenEvent::Type::Leave, {600, 700}, now);
    now += App::kPalmMs + 50;
    display.tap({200, 900}, now);  // a finger later is a finger again
    run(6);
    CHECK(screen->gestures == 1);
}

TEST_CASE("pen ink: the pen's thickness: the saved ink, the system's line, kept for the next book") {
    InkRig rig;
    CHECK(rig.nav.systemInkWidth == ReaderScreen::kInkWidthPx);  // medium by default
    rig.reader->setPenWidth(2, rig.nav);
    CHECK(rig.nav.systemInkWidth == 11);
    rig.stroke({{300, 400}, {380, 430}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    CHECK(nlohmann::json::parse(rig.inks()[0].position)["width"] == 11);
    auto other = std::make_unique<ReaderScreen>(rig.row, "book.pdf", DocType::Pdf, [] {
        return std::make_unique<RenderWorker>([](DocType) { return std::make_unique<FakeEngine>(); });
    }, 6);
    rig.nav.systemInkWidth = 0;
    other->onShow(rig.nav);
    CHECK(other->penWidth() == 2);
    CHECK(rig.nav.systemInkWidth == 11);
}

TEST_CASE("pen ink: in a group the eraser leaves another member's ink alone, and still erases the user's own") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 400}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    rig.stroke({{300, 900}, {380, 900}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 2; }));
    REQUIRE(rig.settle([&] {
        int n = 0;
        for (const auto& b : rig.reader->highlights()) n += b.kind == HighlightBox::Kind::Ink;
        return n == 2;
    }));
    // Both now in an editable group; the first is another member's, synced from Zotero.
    rig.lib.setUser(55, "pavel");
    Library::GroupMeta g;
    g.id = 4242;
    g.version = 1;
    g.name = "Lab";
    g.libraryEditing = g.fileEditing = "members";
    rig.lib.upsertGroup(g);
    rig.lib.setGroupAccess(4242, true, true);
    auto inks = rig.inks();
    std::sort(inks.begin(), inks.end(), [](const auto& a, const auto& b) {
        return nlohmann::json::parse(a.position)["paths"][0][1] < nlohmann::json::parse(b.position)["paths"][0][1];
    });
    const std::string theirs = inks[0].key, mine = inks[1].key;
    rig.db.exec("UPDATE annotations SET lib = 4242, dirty = 0, version = 5, createdHere = 0, authorId = 99, "
                "authorName = 'Anna' WHERE key = '" + theirs + "'");
    rig.db.exec("UPDATE annotations SET lib = 4242 WHERE key = '" + mine + "'");
    REQUIRE_FALSE(rig.lib.annotationEditable(theirs));
    REQUIRE(rig.lib.annotationEditable(mine));
    rig.stroke({{340, 380}, {340, 420}}, /*eraser*/ true);  // across theirs
    auto still = rig.lib.annotation(theirs);
    REQUIRE(still);
    CHECK_FALSE(still->deletedHere);
    CHECK_FALSE(still->dirty);
    rig.stroke({{340, 880}, {340, 920}}, /*eraser*/ true);  // across the user's own
    CHECK_FALSE(rig.lib.annotation(mine));
    CHECK(rig.inks().size() == 1);
}

// ---- Palm rejection for page turns, and the side button set to Highlight ----

namespace {

Gesture fingerTap(Point p) { return Gesture{GestureType::Tap, p, p, Direction::None, 0, 0}; }  // finger 0: a real touch

}  // namespace

TEST_CASE("palm: a finger's page-turn tap waits for the pen; the pen coming makes it the palm") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);  // a pen on this Kindle
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
    rig.nav.now += 5000;  // long after writing

    // The hand settles to write: a brief touch at the edge, then the pen comes.
    rig.reader->onGesture(fingerTap({1150, 700}), rig.nav);
    CHECK_FALSE(rig.reader->midTurn());
    REQUIRE_FALSE(rig.nav.wakeAts.empty());
    CHECK(rig.nav.wakeAts.back() == rig.nav.now + 300);
    rig.nav.now += 150;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
    rig.nav.now += 5000;
    rig.settle([] { return false; });
    CHECK(rig.reader->page() == 0);

    // A finger's tap with no pen after it turns, 0.3 s later.
    rig.reader->onGesture(fingerTap({1150, 700}), rig.nav);
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.reader->midTurn());
    rig.nav.now += 300;
    REQUIRE(rig.settle([&] { return rig.reader->page() == 1; }));

    // A pen stroke used as a finger (or a synthetic tap) isn't held back.
    rig.reader->onGesture(Gesture{GestureType::Tap, {1150, 700}, {1150, 700}, Direction::None, 0, kPenFinger}, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->page() == 2; }));
}

TEST_CASE("palm: right after the pen, a finger's tap or swipe doesn't turn the page") {
    InkRig rig;
    rig.stroke({{300, 400}, {340, 410}, {380, 430}});
    rig.nav.now += 500;
    rig.reader->onGesture(fingerTap({1150, 700}), rig.nav);
    Gesture swipe{GestureType::Swipe, {200, 700}, {900, 700}, Direction::Left, 0, 0};
    rig.reader->onGesture(swipe, rig.nav);
    rig.nav.now += 400;
    rig.settle([] { return false; });
    CHECK(rig.reader->page() == 0);
    rig.nav.now += 2000;  // writing is over: the finger turns pages again, once the pen hasn't come
    rig.reader->onGesture(swipe, rig.nav);
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.reader->midTurn());  // held: a palm sliding to rest swipes too
    rig.nav.now += 300;
    REQUIRE(rig.settle([&] { return rig.reader->page() == 1; }));
}

TEST_CASE("palm: on a Kindle whose pen was never used, a tap turns at once") {
    InkRig rig;  // no pen event yet on this Kindle
    rig.reader->onGesture(fingerTap({1150, 700}), rig.nav);
    CHECK((rig.reader->midTurn() || rig.reader->page() == 1));
}

TEST_CASE("pen button set to Highlight: a stroke over text with the button held highlights it on lift, without the bar") {
    InkRig rig;
    rig.reader->setPenButtonHighlights(true, rig.nav);
    CHECK(rig.nav.device().get("penButton").value_or("") == "highlight");
    auto held = [](PenEvent::Type t, Point p) {
        PenEvent e = pen(t, p);
        e.button = true;
        return e;
    };
    CHECK(rig.reader->onPen(held(PenEvent::Type::Near, {130, 210}), rig.nav) == false);
    CHECK(rig.reader->onPen(held(PenEvent::Type::Down, {130, 210}), rig.nav));  // taken: not a finger
    rig.reader->onPen(held(PenEvent::Type::Move, {330, 215}), rig.nav);
    rig.reader->onPen(held(PenEvent::Type::Move, {530, 270}), rig.nav);
    rig.reader->onPen(held(PenEvent::Type::Up, {530, 270}), rig.nav);
    std::vector<AnnotationRecord> highlights;
    REQUIRE(rig.settle([&] {
        highlights.clear();
        for (auto& a : rig.lib.annotationsFor(rig.row.attachmentKey))
            if (a.type == "highlight" && a.createdHere) highlights.push_back(a);
        return !highlights.empty();
    }));
    CHECK(highlights[0].text.rfind("p0w0 ", 0) == 0);
    CHECK(highlights[0].text.find("p0w14") != std::string::npos);  // to where the pen lifted
    CHECK(rig.reader->annotationBar() == nullptr);
    CHECK_FALSE(rig.reader->selection());
    CHECK(highlights.size() == 1);
}

TEST_CASE("pen button set to Select (the default): the button makes the pen a finger, nothing is saved") {
    InkRig rig;
    CHECK_FALSE(rig.reader->penButtonHighlights());
    PenEvent down = pen(PenEvent::Type::Down, {130, 210});
    down.button = true;
    CHECK_FALSE(rig.reader->onPen(down, rig.nav));  // App feeds it to the gestures as a finger
}

// ---- Pen controls in the footer: colours and Undo ----

TEST_CASE("pen controls: the colour chip opens a palette; its ink row colours the next ink, its other row the highlights") {
    InkRig rig;
    CHECK_FALSE(rig.reader->penControls());  // no pen yet on this Kindle
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
    REQUIRE(rig.reader->penControls());
    rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
    REQUIRE(rig.reader->paletteOpen());
    CHECK(rig.reader->page() == 0);  // the chip, not a page turn
    rig.reader->onGesture(tapAt(ReaderScreen::paletteDot(1, 4).center()), rig.nav);  // ink: blue (black, yellow, red, green, blue)
    CHECK_FALSE(rig.reader->paletteOpen());
    CHECK(rig.reader->inkColour() == "#2ea8e5");
    CHECK(rig.nav.device().get("inkColour").value_or("") == "#2ea8e5");
    rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
    rig.reader->onGesture(tapAt(ReaderScreen::paletteDot(0, 1).center()), rig.nav);  // highlight: red
    CHECK(rig.reader->highlightColour() == "#ff6666");
    CHECK(rig.nav.device().get("annotationColour").value_or("") == "#ff6666");

    rig.stroke({{300, 400}, {380, 430}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    CHECK(rig.inks()[0].color == "#2ea8e5");

    // A tap outside the palette closes it without choosing.
    rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
    rig.reader->onGesture(tapAt({600, 300}), rig.nav);
    CHECK_FALSE(rig.reader->paletteOpen());
    CHECK(rig.reader->inkColour() == "#2ea8e5");
}

TEST_CASE("pen controls: changing the ink colour mid-writing keeps the strokes so far in theirs") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 430}});  // black, not saved yet
    rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
    rig.reader->onGesture(tapAt(ReaderScreen::paletteDot(1, 2).center()), rig.nav);  // red
    rig.stroke({{300, 600}, {380, 630}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 2; }));
    std::set<std::string> colours;
    for (const auto& a : rig.inks()) colours.insert(a.color);
    CHECK(colours == std::set<std::string>{"#000000", "#ff6666"});
}

TEST_CASE("pen controls: Undo takes the last stroke back, written, being saved or saved") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 430}});
    rig.stroke({{300, 500}, {380, 530}});
    rig.reader->onTick(rig.nav);
    CHECK(rig.reader->canUndoInk());
    // Not saved yet: the strokes go one by one.
    rig.reader->onGesture(tapAt(rig.reader->undoRect().center()), rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 1);
    CHECK(rig.reader->page() == 0);
    // Saved: the annotation loses its last stroke, then goes.
    rig.stroke({{300, 600}, {380, 630}});
    rig.nav.now += ReaderScreen::kInkCommitMs;
    REQUIRE(rig.settle([&] { return rig.inks().size() == 1; }));
    REQUIRE(nlohmann::json::parse(rig.inks()[0].position)["paths"].size() == 2);
    rig.reader->onTick(rig.nav);
    rig.reader->onGesture(tapAt(rig.reader->undoRect().center()), rig.nav);
    REQUIRE(rig.inks().size() == 1);
    const auto pos = nlohmann::json::parse(rig.inks()[0].position);
    REQUIRE(pos["paths"].size() == 1);
    CHECK(pos["paths"][0][1].get<double>() < 450);  // the first stroke (y 400..430) stays
    rig.reader->onGesture(tapAt(rig.reader->undoRect().center()), rig.nav);
    CHECK(rig.inks().empty());
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.reader->canUndoInk());
}

TEST_CASE("pen controls: Undo belongs to the page it was written on, and a tap on it isn't a turn") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 430}});
    rig.reader->onGesture(tapAt({1150, 700}), rig.nav);  // turn: the stroke is sent
    REQUIRE(rig.settle([&] { return rig.reader->page() == 1 && !rig.inks().empty(); }));
    CHECK_FALSE(rig.reader->canUndoInk());
    rig.reader->onGesture(tapAt({100, 700}), rig.nav);  // back
    REQUIRE(rig.settle([&] { return rig.reader->page() == 0; }));
    CHECK(rig.reader->canUndoInk());
}

// ---- Audit fixes (0.15.3) ----

TEST_CASE("audit: a side-button stroke that became an area leaves a finger's next selection with its bar") {
    InkRig rig;
    rig.reader->setPenButtonHighlights(true, rig.nav);
    auto held = [](PenEvent::Type t, Point p) {
        PenEvent e = pen(t, p);
        e.button = true;
        return e;
    };
    rig.reader->onPen(held(PenEvent::Type::Near, {130, 120}), rig.nav);
    rig.reader->onPen(held(PenEvent::Type::Down, {130, 120}), rig.nav);  // above the text: an area
    rig.settle([] { return false; });
    rig.reader->onPen(held(PenEvent::Type::Move, {400, 160}), rig.nav);
    rig.reader->onPen(held(PenEvent::Type::Up, {400, 160}), rig.nav);
    rig.settle([] { return false; });
    rig.reader->onGesture(Gesture{GestureType::LongPress, {130, 210}, {130, 210}}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::LongPressUp, {130, 210}, {130, 210}}, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->annotationBar() != nullptr; }));
    for (const auto& a : rig.lib.annotationsFor(rig.row.attachmentKey)) CHECK_FALSE((a.createdHere && a.type == "highlight"));
}

TEST_CASE("audit: the pen doesn't write over the open palette") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
    rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
    REQUIRE(rig.reader->paletteOpen());
    CHECK_FALSE(rig.reader->onPen(pen(PenEvent::Type::Down, ReaderScreen::paletteDot(1, 3).center()), rig.nav));
    CHECK(rig.reader->pendingInkStrokes() == 0);
}

TEST_CASE("audit: a finger's tap on Undo waits for the pen too; the pen coming keeps the stroke") {
    InkRig rig;
    rig.stroke({{300, 400}, {380, 430}});
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.reader->canUndoInk());
    rig.reader->onGesture(fingerTap(rig.reader->undoRect().center()), rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 1);  // held
    rig.nav.now += 100;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);  // it was the palm
    rig.nav.now += 1000;
    rig.reader->onTick(rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 1);
    rig.nav.now += 3000;  // a deliberate tap: Undo after the wait
    rig.reader->onGesture(fingerTap(rig.reader->undoRect().center()), rig.nav);
    rig.nav.now += 300;
    rig.reader->onTick(rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 0);
}

TEST_CASE("audit: a held page-turn tap doesn't fire behind the menus, nor past the last page") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(fingerTap({1150, 700}), rig.nav);  // held
    rig.reader->onGesture(fingerTap({618, 700}), rig.nav);   // the middle: the menus, held too
    CHECK_FALSE(rig.reader->menusOpen());
    rig.nav.now += 300;
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.reader->menusOpen());  // the menus win: no turn behind them
    rig.nav.now += 400;
    rig.settle([] { return false; });
    CHECK(rig.reader->page() == 0);

    InkRig end;
    end.reader->turnTo(98);
    REQUIRE(end.settle([&] { return end.reader->page() == 98; }));
    end.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), end.nav);
    end.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), end.nav);
    end.nav.now += 5000;
    end.reader->onGesture(fingerTap({1150, 700}), end.nav);
    end.reader->onGesture(fingerTap({1150, 700}), end.nav);  // two quick taps on the second-to-last page
    end.nav.now += 300;
    REQUIRE(end.settle([&] { return end.reader->page() == 99; }));  // the last page, not past it
}

// ---- The pen only writes; the palm opens nothing ----

namespace {

// InkRig with one highlight from Zotero on the first page, drawn at {100, 200, 600, 50} (FakeEngine).
void addHighlight(InkRig& rig) {
    AnnotationRecord a;
    a.key = "PALMHL01";
    a.parentKey = rig.row.attachmentKey;
    a.type = "highlight";
    a.color = "#ffd400";
    a.pageLabel = "0";
    a.position = R"({"fake":0})";
    rig.lib.upsertAnnotation(a);
    SyncEvent done;
    done.kind = SyncEvent::Kind::SyncFinished;
    rig.reader->onSyncEvent(done, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->highlights().size() == 1; }));
}

}  // namespace

TEST_CASE("pen only: a pen tap anywhere in writing mode is ink, never an editor, menus, or a turn") {
    InkRig rig;
    addHighlight(rig);
    const Point beside{400, 265};  // 15 px under the highlight: within a fingertip of it
    rig.reader->onPen(pen(PenEvent::Type::Near, beside), rig.nav);
    CHECK(rig.reader->onPen(pen(PenEvent::Type::Down, beside), rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Up, beside), rig.nav);
    CHECK_FALSE(rig.reader->annotationEditor());
    CHECK(rig.reader->pendingInkStrokes() == 1);  // the dot stays
    rig.reader->onPen(pen(PenEvent::Type::Down, {400, 225}), rig.nav);  // on it, after the dot
    rig.reader->onPen(pen(PenEvent::Type::Up, {400, 225}), rig.nav);
    CHECK_FALSE(rig.reader->annotationEditor());

    // Away from annotations, a quick pen touch in the middle or margin also stays ink (no menus, no turn).
    InkRig away;
    away.reader->onPen(pen(PenEvent::Type::Near, {618, 900}), away.nav);
    CHECK(away.reader->onPen(pen(PenEvent::Type::Down, {618, 900}), away.nav));
    away.reader->onPen(pen(PenEvent::Type::Up, {618, 900}), away.nav);
    CHECK_FALSE(away.reader->menusOpen());
    CHECK(away.reader->pendingInkStrokes() == 1);

    InkRig margin;
    margin.reader->onPen(pen(PenEvent::Type::Near, {1150, 700}), margin.nav);
    CHECK(margin.reader->onPen(pen(PenEvent::Type::Down, {1150, 700}), margin.nav));
    margin.reader->onPen(pen(PenEvent::Type::Up, {1150, 700}), margin.nav);
    CHECK(margin.reader->page() == 0);
    CHECK(margin.reader->pendingInkStrokes() == 1);
}

TEST_CASE("palm: a finger's tap on a highlight waits for the pen; the pen coming makes it the palm") {
    InkRig rig;
    addHighlight(rig);
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);  // a pen on this Kindle
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(fingerTap({400, 225}), rig.nav);
    CHECK_FALSE(rig.reader->annotationEditor());
    rig.nav.now += 150;
    rig.reader->onPen(pen(PenEvent::Type::Near, {420, 300}), rig.nav);  // the hand was settling to write
    rig.reader->onPen(pen(PenEvent::Type::Leave, {420, 300}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.reader->annotationEditor());

    // No pen after it: the editor opens, 0.3 s later.
    rig.reader->onGesture(fingerTap({400, 225}), rig.nav);
    rig.nav.now += 300;
    rig.reader->onTick(rig.nav);
    CHECK(rig.reader->annotationEditor());
}

TEST_CASE("palm: a finger's tap in the middle waits for the pen before the menus; the pen coming drops it") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(fingerTap({618, 700}), rig.nav);
    CHECK_FALSE(rig.reader->menusOpen());
    rig.nav.now += 100;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.nav.now += 1000;
    rig.reader->onTick(rig.nav);
    CHECK_FALSE(rig.reader->menusOpen());
    // The pen writes: nothing took it.
    CHECK(rig.reader->onPen(pen(PenEvent::Type::Down, {600, 900}), rig.nav));
}

TEST_CASE("palm: a hand resting long enough to select, then the pen comes: the selection goes, the pen writes") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(Gesture{GestureType::LongPress, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    rig.settle([] { return false; });
    rig.nav.now += 200;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);  // App cancels the palm's gesture: no lift comes
    CHECK_FALSE(rig.reader->selection());
    CHECK_FALSE(rig.reader->drawnArea());
    CHECK(rig.reader->onPen(pen(PenEvent::Type::Down, {600, 900}), rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Move, {700, 920}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Up, {700, 920}), rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 1);

    // Right after writing, a hand resting long doesn't select at all.
    rig.nav.now += 200;
    rig.reader->onGesture(Gesture{GestureType::LongPress, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->selection());
}

TEST_CASE("palm: a finger's long press, lifted, keeps its selection when the pen comes later") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(Gesture{GestureType::LongPress, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::LongPressUp, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->annotationBar() != nullptr; }));
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    CHECK(rig.reader->selection());
}

TEST_CASE("palm: a finger's tap on the bookmark corner waits for the pen and is ignored right after writing") {
    InkRig rig;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    const Point corner = ReaderScreen::bookmarkRect().center();

    // Right after writing (within kAfterPenMs): ignored completely.
    rig.nav.now += 200;
    rig.reader->onGesture(fingerTap(corner), rig.nav);
    rig.nav.now += 500;
    rig.reader->onTick(rig.nav);
    CHECK(rig.lib.bookmarks(rig.row.attachmentKey).empty());

    // Later, a tap that's followed by the pen within 0.3 s is dropped as a palm.
    rig.nav.now += 5000;
    rig.reader->onGesture(fingerTap(corner), rig.nav);
    CHECK(rig.lib.bookmarks(rig.row.attachmentKey).empty());
    rig.nav.now += 100;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onTick(rig.nav);
    CHECK(rig.lib.bookmarks(rig.row.attachmentKey).empty());

    // With no pen after it, the bookmark toggles 0.3 s later.
    rig.reader->onGesture(fingerTap(corner), rig.nav);
    rig.nav.now += 300;
    rig.reader->onTick(rig.nav);
    CHECK(rig.lib.bookmarks(rig.row.attachmentKey).size() == 1);
}

TEST_CASE("palm & pen: PDF links wait for the pen on finger tap and stay ink on pen tap") {
    InkRig rig;
    // Turn to page 3 (FakeEngine puts a reference link at {600, 1000, 100, 40}).
    for (int i = 0; i < 3; ++i) {
        rig.reader->onGesture(tapAt({1150, 700}), rig.nav);
        REQUIRE(rig.settle([&] { return rig.reader->page() == i + 1; }));
    }
    const Point linkPt{650, 1020};

    // Quick pen dot right on the link stays ink; no link popup.
    rig.reader->onPen(pen(PenEvent::Type::Near, linkPt), rig.nav);
    CHECK(rig.reader->onPen(pen(PenEvent::Type::Down, linkPt), rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Up, linkPt), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, linkPt), rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->linkPopup());
    CHECK(rig.reader->pendingInkStrokes() == 1);

    // Palm tap right after writing (within kAfterPenMs): ignored.
    rig.nav.now += 200;
    rig.reader->onGesture(fingerTap(linkPt), rig.nav);
    rig.nav.now += 500;
    rig.reader->onTick(rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->linkPopup());

    // Later, finger tap on the link waits 0.3 s; pen arriving drops it.
    rig.nav.now += 5000;
    rig.reader->onGesture(fingerTap(linkPt), rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->linkPopup());
    rig.nav.now += 100;
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onTick(rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->linkPopup());

    // Deliberate finger tap with no pen opens the link popup 0.3 s later.
    rig.reader->onGesture(fingerTap(linkPt), rig.nav);
    rig.nav.now += 300;
    rig.reader->onTick(rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->linkPopup().has_value(); }));
}

TEST_CASE("palm: a finger's long press lifted before selection arrives is dropped when the pen comes") {
    InkRig rig(DocType::Pdf, 80);  // slow worker so selection hasn't answered when pen arrives
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 900}), rig.nav);
    rig.nav.now += 5000;
    rig.reader->onGesture(Gesture{GestureType::LongPress, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::LongPressUp, {130, 210}, {130, 210}, Direction::None, 0, 0}, rig.nav);
    // Pen comes before worker answers the selection request.
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 900}), rig.nav);
    rig.settle([] { return false; });
    CHECK_FALSE(rig.reader->selection());
    CHECK_FALSE(rig.reader->annotationBar());
    CHECK(rig.reader->onPen(pen(PenEvent::Type::Down, {600, 900}), rig.nav));
}

TEST_CASE("pen & highlight footer popover: mode toggles stay open, colour dots apply and close; EPUB shows highlight only") {
    {
        InkRig rig(DocType::Pdf);
        rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
        rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
        REQUIRE(rig.reader->penControls());

        rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
        REQUIRE(rig.reader->paletteOpen());
        CHECK(rig.reader->paletteBounds() == ReaderScreen::paletteRect());

        // Mode & width toggles apply immediately and keep the popover open.
        // PDF order: 0 Write, 1 Tap, 2 Highlight, 3 Underline.
        rig.reader->onGesture(tapAt(rig.reader->paletteSideButtonRect(2).center()), rig.nav);
        CHECK(rig.reader->penButtonHighlights());
        CHECK(rig.reader->penButtonAction() == ReaderScreen::PenAction::Highlight);
        CHECK(rig.reader->paletteOpen());
        rig.reader->onGesture(tapAt(rig.reader->paletteSideButtonRect(3).center()), rig.nav);
        CHECK(rig.reader->penButtonAction() == ReaderScreen::PenAction::Underline);
        CHECK(rig.nav.device().get("penButton").value_or("") == "underline");
        CHECK(rig.reader->paletteOpen());
        rig.reader->onGesture(tapAt(rig.reader->palettePenModeRect(1).center()), rig.nav);
        CHECK_FALSE(rig.reader->penWrites());
        CHECK(rig.reader->penAction() == ReaderScreen::PenAction::Tap);
        CHECK(rig.reader->paletteOpen());
        rig.reader->onGesture(tapAt(rig.reader->palettePenWidthRect(2).center()), rig.nav);
        CHECK(rig.reader->penWidth() == 2);
        CHECK(rig.reader->paletteOpen());

        // Tapping a colour dot picks it and closes the popover.
        rig.reader->onGesture(tapAt(rig.reader->paletteDotRect(0, 2).center()), rig.nav);
        CHECK(rig.reader->highlightColour() == "#5fb236");
        CHECK_FALSE(rig.reader->paletteOpen());

        // With Side button set to Underline, dragging with the side button saves an underline directly.
        PenEvent down = pen(PenEvent::Type::Down, {130, 210});
        down.button = true;
        REQUIRE(rig.reader->onPen(down, rig.nav));
        PenEvent move = pen(PenEvent::Type::Move, {500, 240});
        move.button = true;
        rig.reader->onPen(move, rig.nav);
        PenEvent up = pen(PenEvent::Type::Up, {500, 240});
        up.button = true;
        rig.reader->onPen(up, rig.nav);
        std::vector<AnnotationRecord> underlines;
        REQUIRE(rig.settle([&] {
            underlines.clear();
            for (auto& a : rig.lib.annotationsFor(rig.row.attachmentKey))
                if (a.type == "underline" && a.createdHere) underlines.push_back(a);
            return !underlines.empty();
        }));
        CHECK(underlines.size() == 1);
        CHECK(underlines[0].color == "#5fb236");
        CHECK(rig.reader->annotationBar() == nullptr);
    }

    {
        InkRig rig(DocType::Epub);
        rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
        rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);
        REQUIRE(rig.reader->penControls());

        // EPUB footer popover is compact (Pen/Side-button actions + Highlight colour; no Ink width/dots).
        // EPUB action slots: 0 Tap, 1 Highlight, 2 Underline.
        rig.reader->onGesture(tapAt(rig.reader->colourChipRect().center()), rig.nav);
        REQUIRE(rig.reader->paletteOpen());
        CHECK(rig.reader->paletteBounds().h < ReaderScreen::paletteRect().h);
        CHECK_FALSE(rig.reader->palettePenModeRect(0).empty());
        CHECK(rig.reader->palettePenModeRect(3).empty());
        CHECK(rig.reader->palettePenWidthRect(0).empty());
        CHECK(rig.reader->paletteDotRect(1, 0).empty());

        rig.reader->onGesture(tapAt(rig.reader->paletteSideButtonRect(1).center()), rig.nav);
        CHECK(rig.reader->penButtonHighlights());
        CHECK(rig.reader->paletteOpen());
        rig.reader->onGesture(tapAt(rig.reader->palettePenModeRect(2).center()), rig.nav);
        CHECK(rig.reader->penAction() == ReaderScreen::PenAction::Underline);
        CHECK(rig.reader->paletteOpen());
        rig.reader->onGesture(tapAt(rig.reader->paletteDotRect(0, 1).center()), rig.nav);
        CHECK(rig.reader->highlightColour() == "#ff6666");
        CHECK_FALSE(rig.reader->paletteOpen());

        // Top-bar Pen icon also works on EPUB and exposes Pen + Side button (3 actions each) + Highlight colour.
        rig.reader->onGesture(tapAt({618, 700}), rig.nav);
        REQUIRE(rig.reader->menus());
        REQUIRE(rig.reader->menus()->showsPenOptions());
        rig.reader->onGesture(tapAt(ReaderMenus::penIconRect().center()), rig.nav);
        REQUIRE(rig.reader->menus()->penOpen());
        CHECK_FALSE(rig.reader->menus()->penRect(0).empty());
        CHECK(rig.reader->menus()->penRect(3).empty());
        rig.reader->onGesture(tapAt(rig.reader->menus()->penButtonRect(0).center()), rig.nav);
        CHECK_FALSE(rig.reader->penButtonHighlights());
        Canvas c(metrics().width, metrics().height);
        rig.reader->draw(c);
    }
}

TEST_CASE("symmetric pen actions: Pen=Underline + Side button=Highlight, immediate finger turn, stationary pen tap edits") {
    InkRig rig(DocType::Pdf);
    rig.reader->onPen(pen(PenEvent::Type::Near, {600, 600}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Leave, {600, 600}), rig.nav);

    // Assign Pen = Underline, Side button = Highlight.
    rig.reader->setPenAction(ReaderScreen::PenAction::Underline, rig.nav);
    rig.reader->setPenButtonAction(ReaderScreen::PenAction::Highlight, rig.nav);
    CHECK(rig.nav.device().get("penMode").value_or("") == "underline");
    CHECK(rig.nav.device().get("penButton").value_or("") == "highlight");
    CHECK_FALSE(static_cast<const Screen*>(rig.reader.get())->wantsSystemInk());

    // 1. Plain pen drag over text saves an underline directly (no side button needed).
    REQUIRE(rig.reader->onPen(pen(PenEvent::Type::Down, {130, 210}), rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Move, {500, 240}), rig.nav);
    rig.reader->onPen(pen(PenEvent::Type::Up, {500, 240}), rig.nav);
    REQUIRE(rig.settle([&] {
        for (auto& a : rig.lib.annotationsFor(rig.row.attachmentKey))
            if (a.type == "underline" && a.createdHere) return true;
        return false;
    }));

    // 2. Side-button drag over text saves a highlight directly.
    PenEvent down = pen(PenEvent::Type::Down, {130, 210});
    down.button = true;
    REQUIRE(rig.reader->onPen(down, rig.nav));
    PenEvent move = pen(PenEvent::Type::Move, {500, 240});
    move.button = true;
    rig.reader->onPen(move, rig.nav);
    PenEvent up = pen(PenEvent::Type::Up, {500, 240});
    up.button = true;
    rig.reader->onPen(up, rig.nav);
    REQUIRE(rig.settle([&] {
        for (auto& a : rig.lib.annotationsFor(rig.row.attachmentKey))
            if (a.type == "highlight" && a.createdHere) return true;
        return false;
    }));

    // 3. Stationary pen tap on an existing annotation in Underline mode opens its editor instead of duplicating.
    REQUIRE(rig.settle([&] { return !rig.reader->highlights().empty(); }));
    const Point onAnn = rig.reader->highlights().front().rect.center();
    REQUIRE(rig.reader->onPen(pen(PenEvent::Type::Down, onAnn), rig.nav));
    rig.reader->onPen(pen(PenEvent::Type::Up, onAnn), rig.nav);
    REQUIRE(rig.reader->annotationEditor() != nullptr);
    rig.reader->onGesture(tapAt({10, 10}), rig.nav);  // close editor
    CHECK(rig.reader->annotationEditor() == nullptr);

    // 4. Finger tap on right edge turns the page immediately (no palm-wait delay when Pen != Write).
    Gesture rightTap = tapAt({1100, 700});
    rightTap.finger = 1;
    rig.reader->onGesture(rightTap, rig.nav);
    REQUIRE(rig.settle([&] { return rig.reader->page() == 1 && !rig.reader->turning(); }));

    // 5. Side button = Write writes PDF ink strokes when held.
    rig.reader->setPenAction(ReaderScreen::PenAction::Tap, rig.nav);
    rig.reader->setPenButtonAction(ReaderScreen::PenAction::Write, rig.nav);
    CHECK(rig.nav.device().get("penButton").value_or("") == "write");
    PenEvent wDown = pen(PenEvent::Type::Down, {400, 600});
    wDown.button = true;
    CHECK(rig.reader->onPen(wDown, rig.nav));
    PenEvent wMove = pen(PenEvent::Type::Move, {520, 620});
    wMove.button = true;
    rig.reader->onPen(wMove, rig.nav);
    PenEvent wUp = pen(PenEvent::Type::Up, {520, 620});
    wUp.button = true;
    rig.reader->onPen(wUp, rig.nav);
    CHECK(rig.reader->pendingInkStrokes() == 1);
}

TEST_CASE("pen ink: smooth stroke sampling and sub-pixel PDF export keep curves smooth and corners crisp") {
    // 1. Dots and straight lines stay minimal.
    CHECK(sampleSmoothStrokePoints({{10.0, 20.0}}).size() == 1);
    CHECK(sampleSmoothStrokePoints({{10.0, 20.0}, {110.0, 20.0}}).size() == 2);

    // 2. Sharp V-corner is preserved verbatim without rounding off the apex.
    const std::vector<StrokeVec2> vShape{{100.0, 100.0}, {150.0, 200.0}, {200.0, 100.0}};
    const auto vSampled = sampleSmoothStrokePoints(vShape, 0.25);
    bool sawApex = false;
    for (const auto& pt : vSampled)
        if (std::hypot(pt.x - 150.0, pt.y - 200.0) < 0.01) sawApex = true;
    CHECK(sawApex);

    // 3. Curved arc is adaptively subdivided in PdfEngine::inkPositionSmooth while straight line stays 2 pts.
    UserError err;
    auto pdf = loadEngine(DocType::Pdf, EngineEnv{}, &err);
    REQUIRE(pdf);
    REQUIRE(pdf->open("tests/data/pdf/sample.pdf", &err));
    const std::vector<StrokeVec2> arc{{200.0, 300.0}, {240.0, 240.0}, {320.0, 240.0}, {360.0, 300.0}};
    const std::vector<StrokeVec2> straight{{500.0, 800.0}, {650.0, 800.0}};
    auto placed = pdf->inkPositionSmooth(1, {arc, straight}, 4);
    REQUIRE(placed);
    const auto pos = nlohmann::json::parse(placed->position);
    REQUIRE(pos["paths"].size() == 2);
    CHECK(pos["paths"][0].size() > arc.size() * 2);  // curved arc adaptively subdivided
    CHECK(pos["paths"][1].size() == 4);              // straight line stays 2 points (4 numbers)

    // 4. highlights() populates exact sub-pixel smoothPaths alongside integer paths.
    AnnotationRecord a;
    a.key = "INKSM001";
    a.type = "ink";
    a.color = "#000000";
    a.position = placed->position;
    auto boxes = pdf->highlights(1, {a});
    REQUIRE(boxes.size() == 1);
    REQUIRE(boxes[0].paths.size() == 2);
    REQUIRE(boxes[0].smoothPaths.size() == 2);
    CHECK(boxes[0].smoothPaths[0].size() == pos["paths"][0].size() / 2);
    CHECK(std::abs(boxes[0].smoothPaths[0].front().x - 200.0) <= 1.0);
    CHECK(std::abs(boxes[0].smoothPaths[0].back().x - 360.0) <= 1.0);
}
