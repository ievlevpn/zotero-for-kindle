// Native Kindle handwriting keyboard (cursive HWR over LIPC) parser, fallback, and WetInk handoff.

#include <doctest/doctest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/wake.h"
#include "fake_display.h"
#include "fake_lipc.h"
#include "fake_nav.h"
#include "platform/keyboard.h"
#include "screens/read_tag.h"
#include "screens/search.h"
#include "screens/setup.h"
#include "store/db.h"
#include "store/library.h"
#include "ui/text_field.h"

using namespace zk;
using namespace zk::test;

namespace {

class FakeHwrReceiver final : public HwrReceiver {
public:
    explicit FakeHwrReceiver(bool ok) : ok_(ok) {}

    bool start(Sink onProperty) override {
        started = true;
        if (!ok_) return false;
        sink = std::move(onProperty);
        return true;
    }

    void stop() override {
        stopped = true;
        sink = nullptr;
    }

    void deliver(const std::string& prop, const std::string& value) const {
        if (sink) sink(prop, value);
    }

    bool ok_ = false;
    bool started = false;
    bool stopped = false;
    Sink sink;
};

struct TracingLipc final : public Lipc {
    TracingLipc(FakeLipc& inner, std::vector<std::string>& trace) : inner_(inner), trace_(trace) {}
    std::string get(const std::string& pub, const std::string& prop) override { return inner_.get(pub, prop); }
    bool set(const std::string& pub, const std::string& prop, const std::string& value) override {
        trace_.push_back("lipc:" + prop + ":" + value);
        return inner_.set(pub, prop, value);
    }
    FakeLipc& inner_;
    std::vector<std::string>& trace_;
};

}  // namespace

TEST_CASE("keyboard hwr: open argument only enables :1 when handwriting requested and ready") {
    CHECK(keyboardOpenArg(KeyboardMode::Plain, false) == "org.zotero.kindle:abc:0");
    CHECK(keyboardOpenArg(KeyboardMode::Plain, true) == "org.zotero.kindle:abc:0");
    CHECK(keyboardOpenArg(KeyboardMode::Handwriting, false) == "org.zotero.kindle:abc:0");
    CHECK(keyboardOpenArg(KeyboardMode::Handwriting, true) == "org.zotero.kindle:abc:1");
}

TEST_CASE("keyboard hwr: parseKeyboardCommit handles UTF-8, spaces, newlines, and empty") {
    CHECK_FALSE(parseKeyboardCommit("").has_value());

    auto ascii = parseKeyboardCommit("hello world ");
    REQUIRE(ascii.has_value());
    CHECK(ascii->code == KeyEvent::Code::Text);
    CHECK(ascii->text == "hello world ");

    auto uni = parseKeyboardCommit("café Привет 日本語 🦉");
    REQUIRE(uni.has_value());
    CHECK(uni->code == KeyEvent::Code::Text);
    CHECK(uni->text == "café Привет 日本語 🦉");

    for (const char* nl : {"\n", "\r", "\r\n"}) {
        auto ret = parseKeyboardCommit(nl);
        REQUIRE(ret.has_value());
        CHECK(ret->code == KeyEvent::Code::Return);
    }
}

TEST_CASE("keyboard hwr: parseKeyboardDelete supports integer and before:after forms") {
    auto one = parseKeyboardDelete("1");
    REQUIRE(one.has_value());
    CHECK(one->code == KeyEvent::Code::Backspace);
    CHECK(one->deleteBefore == 1);

    auto multi = parseKeyboardDelete("5");
    REQUIRE(multi.has_value());
    CHECK(multi->code == KeyEvent::Code::Backspace);
    CHECK(multi->deleteBefore == 5);

    auto pair = parseKeyboardDelete("3:0");
    REQUIRE(pair.has_value());
    CHECK(pair->code == KeyEvent::Code::Backspace);
    CHECK(pair->deleteBefore == 3);

    auto pairAfter = parseKeyboardDelete("2:4");
    REQUIRE(pairAfter.has_value());
    CHECK(pairAfter->code == KeyEvent::Code::Backspace);
    CHECK(pairAfter->deleteBefore == 2);

    auto clamped = parseKeyboardDelete("999999999");
    REQUIRE(clamped.has_value());
    CHECK(clamped->deleteBefore == 10'000);

    for (const char* bad : {"", "0", "0:0", "0:3", "-1", "abc", "1:", ":1", "1:2:3", "1:x"}) {
        CHECK_FALSE(parseKeyboardDelete(bad).has_value());
    }
}

TEST_CASE("keyboard hwr: parseKeyboardReplace handles before:after:text including colons and UTF-8") {
    auto insert = parseKeyboardReplace("0:0:hello ");
    REQUIRE(insert.has_value());
    CHECK(insert->code == KeyEvent::Code::Replace);
    CHECK(insert->deleteBefore == 0);
    CHECK(insert->text == "hello ");

    auto replace = parseKeyboardReplace("4:0:café");
    REQUIRE(replace.has_value());
    CHECK(replace->code == KeyEvent::Code::Replace);
    CHECK(replace->deleteBefore == 4);
    CHECK(replace->text == "café");

    auto withColons = parseKeyboardReplace("2:0:10:30: http://example.com");
    REQUIRE(withColons.has_value());
    CHECK(withColons->code == KeyEvent::Code::Replace);
    CHECK(withColons->deleteBefore == 2);
    CHECK(withColons->text == "10:30: http://example.com");

    auto delOnly = parseKeyboardReplace("3:0:");
    REQUIRE(delOnly.has_value());
    CHECK(delOnly->code == KeyEvent::Code::Replace);
    CHECK(delOnly->deleteBefore == 3);
    CHECK(delOnly->text.empty());

    auto ret = parseKeyboardReplace("0:0:\n");
    REQUIRE(ret.has_value());
    CHECK(ret->code == KeyEvent::Code::Return);

    for (const char* bad : {"", "0:0:", "abc", "1:2", "-1:0:a", "1:-2:a", "1:x:a", ":0:a", "1::a"}) {
        CHECK_FALSE(parseKeyboardReplace(bad).has_value());
    }
}

TEST_CASE("keyboard hwr: parseKeyboardProperty dispatches known properties and ignores preedit") {
    CHECK(parseKeyboardProperty("keyboardCommit", "hi")->text == "hi");
    CHECK(parseKeyboardProperty("keyboardDelete", "2")->deleteBefore == 2);
    CHECK(parseKeyboardProperty("keyboardReplace", "1:0:y")->text == "y");
    CHECK_FALSE(parseKeyboardProperty("keyboardSetPreeditString", "composing").has_value());
    CHECK_FALSE(parseKeyboardProperty("unknownProp", "x").has_value());
}

TEST_CASE("keyboard hwr: TextField applies multi-char UTF-8 backspace and atomic replace") {
    TextField f;
    f.apply(*parseKeyboardCommit("Привет 🦉"));
    CHECK(f.text() == "Привет 🦉");

    // Delete emoji + space (2 UTF-8 code points).
    f.apply(*parseKeyboardDelete("2"));
    CHECK(f.text() == "Привет");

    // Replace last 3 Cyrillic letters with accented Latin text.
    f.apply(*parseKeyboardReplace("3:0:écis"));
    CHECK(f.text() == "Приécis");

    // Clamps safely when deleting more characters than exist.
    f.apply(*parseKeyboardReplace("99:0:clean"));
    CHECK(f.text() == "clean");

    f.apply(KeyEvent{KeyEvent::Code::Return, ""});
    CHECK(f.submitted());
    f.apply(*parseKeyboardReplace("5:0:again"));
    CHECK_FALSE(f.submitted());
    CHECK(f.text() == "again");
}

TEST_CASE("keyboard hwr: LipcKeyboard silently falls back to :0 when HWR receiver fails") {
    FakeLipc lipc;
    lipc.props["com.lab126.keyboard bounds"] = "0:1672:1860:808";
    auto hwr = std::make_unique<FakeHwrReceiver>(false);
    auto* rawHwr = hwr.get();
    auto kb = makeLipcKeyboard(lipc, std::move(hwr));

    CHECK_FALSE(kb->supportsHandwriting());
    CHECK_FALSE(kb->handwritingActive());
    (void)rawHwr;

    kb->show(KeyboardMode::Handwriting);
    CHECK_FALSE(kb->handwritingActive());
    REQUIRE(lipc.sets.size() == 1);
    CHECK(lipc.sets[0] == "com.lab126.keyboard open org.zotero.kindle:abc:0");

    kb->hide();
    REQUIRE(lipc.sets.size() == 2);
    CHECK(lipc.sets[1] == "com.lab126.keyboard close org.zotero.kindle");
}

TEST_CASE("keyboard hwr: LipcKeyboard switches modes and queues cross-thread events with wakeUi") {
    FakeLipc lipc;
    lipc.props["com.lab126.keyboard bounds"] = "0:1672:1860:808";
    auto hwr = std::make_unique<FakeHwrReceiver>(true);
    auto* rawHwr = hwr.get();
    auto kb = makeLipcKeyboard(lipc, std::move(hwr));

    CHECK(kb->supportsHandwriting());

    static std::atomic<int> wakes{0};
    wakes.store(0);
    uiWakeTaken();
    setUiWaker([] { ++wakes; });

    // Ignored while hidden.
    rawHwr->deliver("keyboardCommit", "ignored");
    CHECK_FALSE(kb->hasPendingEvents());
    CHECK(wakes.load() == 0);
    CHECK_FALSE(uiWakePending());

    // Open in Handwriting mode -> :1.
    kb->show(KeyboardMode::Handwriting);
    CHECK(kb->handwritingActive());
    REQUIRE(lipc.sets.size() == 1);
    CHECK(lipc.sets[0] == "com.lab126.keyboard open org.zotero.kindle:abc:1");

    // Idempotent re-show in same mode does not reopen.
    kb->show(KeyboardMode::Handwriting);
    CHECK(lipc.sets.size() == 1);

    // Deliver from a background thread (as liblipc's D-Bus dispatch thread does).
    std::thread bg([&] {
        rawHwr->deliver("keyboardSetPreeditString", "hel");
        CHECK(wakes.load() == 0);  // preedit is a no-op
        rawHwr->deliver("keyboardCommit", "hel");
        rawHwr->deliver("keyboardReplace", "3:0:hello café ");
        rawHwr->deliver("keyboardDelete", "1");
    });
    bg.join();

    // wakeUi() coalesces until uiWakeTaken(), so at least one wake fired and pending is set.
    CHECK(wakes.load() == 1);
    CHECK(uiWakePending());
    uiWakeTaken();
    CHECK(kb->hasPendingEvents());

    std::vector<KeyEvent> events;
    kb->pollEvents(events);
    CHECK_FALSE(kb->hasPendingEvents());
    REQUIRE(events.size() == 3);
    TextField f;
    for (const auto& e : events) f.apply(e);
    CHECK(f.text() == "hello café");

    // Switching to Plain mode closes :1 and reopens :0; LIPC events in Plain mode are ignored.
    kb->show(KeyboardMode::Plain);
    CHECK_FALSE(kb->handwritingActive());
    REQUIRE(lipc.sets.size() == 3);
    CHECK(lipc.sets[1] == "com.lab126.keyboard close org.zotero.kindle");
    CHECK(lipc.sets[2] == "com.lab126.keyboard open org.zotero.kindle:abc:0");
    rawHwr->deliver("keyboardCommit", "ignored in plain");
    CHECK_FALSE(kb->hasPendingEvents());

    // Closing clears any stale events.
    kb->show(KeyboardMode::Handwriting);
    rawHwr->deliver("keyboardCommit", "stale");
    CHECK(kb->hasPendingEvents());
    kb->hide();
    CHECK_FALSE(kb->hasPendingEvents());

    setUiWaker(nullptr);
}

TEST_CASE("keyboard hwr: App delivers LIPC events to focused screen and suspends WetInk for HWR") {
    struct WriterScreen final : Screen {
        void draw(Canvas&) override {}
        void onGesture(const Gesture&, Nav&) override {}
        void onKey(const KeyEvent& k, Nav&) override { field.apply(k); }
        void onTick(Nav& nav) override {
            if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
        }
        bool wantsSystemInk() const override { return !editing; }
        bool editing = false;
        TextField field;
    };

    FakeDisplay display;
    display.hasInk = true;
    FakeSync sync;
    FakeLipc lipc;
    lipc.props["com.lab126.keyboard bounds"] = "0:1672:1860:808";
    TracingLipc tracingLipc(lipc, display.inkOrder);
    auto hwr = std::make_unique<FakeHwrReceiver>(true);
    auto* rawHwr = hwr.get();
    auto kb = makeLipcKeyboard(tracingLipc, std::move(hwr));

    Db db = Db::open(":memory:");
    Library lib(db);
    App app(display, lib, sync, *kb, [] { return int64_t{0}; });
    auto screen = std::make_unique<WriterScreen>();
    auto* writer = screen.get();
    app.setRoot(0, std::move(screen));
    for (int i = 1; i < 4; ++i) {
        struct Empty final : Screen {
            void draw(Canvas&) override {}
            void onGesture(const Gesture&, Nav&) override {}
        };
        app.setRoot(i, std::make_unique<Empty>());
    }
    app.start();
    app.step(0);
    REQUIRE(display.inkOn);
    REQUIRE_FALSE(display.inkSuspended);

    // Opening Handwriting keyboard suspends WetInk BEFORE com.lab126.keyboard open :1.
    writer->editing = true;
    app.keyboard().show(KeyboardMode::Handwriting);
    CHECK_FALSE(display.inkOn);
    CHECK(display.inkSuspended);
    REQUIRE(display.inkOrder.size() == 2);
    CHECK(display.inkOrder[0] == "suspend");
    CHECK(display.inkOrder[1] == "lipc:open:org.zotero.kindle:abc:1");

    // Recognised handwriting arrives asynchronously and flows through App::step() into the TextField.
    rawHwr->deliver("keyboardCommit", "hello ");
    rawHwr->deliver("keyboardCommit", "wrld");
    rawHwr->deliver("keyboardReplace", "4:0:world!");
    CHECK(app.nextTimeoutMs() == 0);
    app.step(0);
    CHECK(writer->field.text() == "hello world!");
    CHECK_FALSE(display.inkOn);

    // Closing keyboard closes LIPC first, then restores WetInk, and the next tick re-enables pen mode.
    writer->editing = false;
    app.keyboard().hide();
    CHECK_FALSE(display.inkSuspended);
    REQUIRE(display.inkOrder.size() == 4);
    CHECK(display.inkOrder[2] == "lipc:close:org.zotero.kindle");
    CHECK(display.inkOrder[3] == "restore");
    app.step(0);
    CHECK(display.inkOn);
}

TEST_CASE("keyboard hwr: older Scribe without HWR pauses WetInk without disconnecting session") {
    FakeDisplay display;
    display.hasInk = true;
    FakeSync sync;
    FakeLipc lipc;
    auto kb = makeLipcKeyboard(lipc, std::make_unique<FakeHwrReceiver>(false));

    Db db = Db::open(":memory:");
    Library lib(db);
    App app(display, lib, sync, *kb, [] { return int64_t{0}; });
    struct WriterScreen final : Screen {
        void draw(Canvas&) override {}
        void onGesture(const Gesture&, Nav&) override {}
        void onTick(Nav& nav) override { nav.setSystemInk(wants); }
        bool wantsSystemInk() const override { return wants; }
        bool wants = true;
    };
    auto screen = std::make_unique<WriterScreen>();
    auto* writer = screen.get();
    app.setRoot(0, std::move(screen));
    app.start();
    app.step(0);
    REQUIRE(display.inkOn);

    writer->wants = false;
    app.keyboard().show(KeyboardMode::Handwriting);
    CHECK_FALSE(display.inkOn);
    CHECK_FALSE(display.inkSuspended);
    CHECK(display.inkSuspendChanges.empty());
    CHECK(lipc.sets.back() == "com.lab126.keyboard open org.zotero.kindle:abc:0");

    writer->wants = true;
    app.keyboard().hide();
    app.step(0);
    CHECK(display.inkOn);
    CHECK(display.inkSuspendChanges.empty());
}

TEST_CASE("keyboard hwr: free-text screens request Handwriting and Setup keeps Plain") {
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);

    SearchScreen search([](const ItemRow&) {});
    search.onShow(nav);
    CHECK(nav.keyboardFake.lastMode == KeyboardMode::Handwriting);
    CHECK(search.keyboardMode() == KeyboardMode::Handwriting);

    ReadTagScreen readTag;
    readTag.onShow(nav);
    CHECK(nav.keyboardFake.lastMode == KeyboardMode::Handwriting);
    CHECK(readTag.keyboardMode() == KeyboardMode::Handwriting);

    SetupScreen setup(Config{}, false, "", [](const Config&) { return UserError{}; }, [](const Config&, Nav&) {});
    setup.onShow(nav);
    // Tap the API key field in Manual mode.
    if (setup.mode() == SetupScreen::Mode::Pair) {
        const Rect sw = setup.switchModeRect();
        setup.onGesture(tapAt({sw.x + 20, sw.y + 20}), nav);
    }
    const Rect f0 = setup.fieldRect(0);
    setup.onGesture(tapAt({f0.x + 20, f0.y + 20}), nav);
    CHECK(nav.keyboardFake.shown);
    CHECK(nav.keyboardFake.lastMode == KeyboardMode::Plain);
    CHECK(setup.keyboardMode() == KeyboardMode::Plain);
}

TEST_CASE("keyboard clip: App::flush never presents inside keyboard bounds, and repaints keyboard area on hide") {
    ScopedMetrics m(kPw5);
    FakeDisplay display;
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeSync sync;
    FakeLipc lipc;
    // Screen coordinates: kPw5.origin.y == 101, so screen y 1081 maps to window y 980..1547.
    lipc.props["com.lab126.keyboard bounds"] = "0:1081:1236:567";
    auto kb = makeLipcKeyboard(lipc, std::make_unique<FakeHwrReceiver>(true));
    int64_t now = 1000;
    App app(display, lib, sync, *kb, [&] { return now; });

    struct DummyScreen final : Screen {
        void draw(Canvas&) override {}
        void onGesture(const Gesture&, Nav&) override {}
    };
    app.setRoot(0, std::make_unique<DummyScreen>());
    app.start();
    app.step(0);
    display.presents.clear();

    // Open keyboard and request a full-screen redraw: present must stay strictly above kb.y (980).
    app.keyboard().show(KeyboardMode::Handwriting);
    app.redrawAll(Waveform::Quality);
    app.step(0);
    REQUIRE_FALSE(display.presents.empty());
    for (const auto& p : display.presents) {
        CHECK(p.rect.y + p.rect.h <= 980);
    }

    // Hiding the keyboard repaints the uncovered region cleanly.
    display.presents.clear();
    app.keyboard().hide();
    app.step(0);
    REQUIRE_FALSE(display.presents.empty());
    CHECK(display.presents.back().rect.y + display.presents.back().rect.h >= 1547);
}
