#include <doctest/doctest.h>

#include "app/app.h"
#include "app/lifecycle.h"
#include "fake_display.h"
#include "fake_nav.h"
#include "fake_sync.h"
#include "screens/sync_status.h"
#include "store/db.h"

using namespace zk;
using namespace zk::test;

namespace {

struct Blank : Screen {
    void draw(Canvas&) override {}
    void onGesture(const Gesture&, Nav&) override {}
};

struct Reading : Blank {
    bool isReading() const override { return true; }
};

struct Rig {
    FakeDisplay display;
    FakeSync sync;
    FakeKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 10'000'000;
    App app{display, lib, sync, keyboard, [this] { return now += 10; }};
    SyncStatus status;
    bool storage = true;
    int interval = 10;  // the Sync every setting
    Lifecycle life{sync, status, [this] { return interval; }, [this] { return storage; }};
    Rig() {
        for (int i = 0; i < 4; ++i) app.setRoot(i, std::make_unique<Blank>());
        life.attach(app);
        app.start();
        display.presents.clear();
    }
};

}  // namespace

TEST_CASE("lifecycle: background stops periodic sync; foreground flashes, restores it and syncs once online") {
    Rig rig;
    rig.display.lifecycle(InputEvent::Kind::Background);
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    rig.now += 30 * 60'000;
    rig.display.lifecycle(InputEvent::Kind::Foreground);
    rig.app.step(0);
    CHECK(rig.sync.interval == 10);
    CHECK(rig.sync.whenOnline == 1);  // the worker waits for Wi-Fi; the UI thread never probes it
    CHECK(rig.sync.syncs == 0);
    REQUIRE_FALSE(rig.display.presents.empty());
    CHECK(rig.display.presents.back().waveform == Waveform::Full);
}

TEST_CASE("lifecycle: no sync on wake right after a successful sync") {
    Rig rig;
    SyncEvent done;
    done.kind = SyncEvent::Kind::SyncFinished;
    rig.status.onEvent(done, rig.now);
    rig.display.lifecycle(InputEvent::Kind::Background);
    rig.display.lifecycle(InputEvent::Kind::Foreground);
    rig.app.step(0);
    rig.app.step(0);
    CHECK(rig.sync.whenOnline == 0);
}

TEST_CASE("lifecycle: when the app's storage disappears the app quits on the next check") {
    Rig rig;
    rig.storage = false;
    const int64_t start = rig.now;
    rig.now += Lifecycle::kStorageCheckMs;
    rig.app.step(0);
    CHECK(rig.app.quitting());
    CHECK(rig.now - start <= Lifecycle::kStorageCheckMs + 1000);
}

TEST_CASE("lifecycle: MTP mode (storageCheckMs == 0) has zero idle wakeups and still checks on Foreground") {
    FakeDisplay display;
    FakeSync sync;
    FakeKeyboard keyboard;
    Db db{Db::open(":memory:")};
    Library lib{db};
    int64_t now = 10'000'000;
    App app{display, lib, sync, keyboard, [&] { return now += 10; }};
    SyncStatus status;
    bool storage = true;
    Lifecycle life{sync, status, [] { return 10; }, [&] { return storage; }, 0};
    for (int i = 0; i < 4; ++i) app.setRoot(i, std::make_unique<Blank>());
    life.attach(app);
    app.start();
    app.step(0);
    CHECK(app.nextTimeoutMs() == -1);  // no periodic wakeup while idle
    storage = false;
    now += 10 * 60'000;
    app.step(0);
    CHECK_FALSE(app.quitting());
    display.lifecycle(InputEvent::Kind::Background);
    app.step(0);
    display.lifecycle(InputEvent::Kind::Foreground);
    app.step(0);
    CHECK(app.quitting());  // checked immediately on Foreground
}

TEST_CASE("lifecycle: a failed last sync is retried on wake even if it was recent") {
    Rig rig;
    SyncEvent failed;
    failed.kind = SyncEvent::Kind::SyncFinished;
    failed.error = UserError{ErrorKind::NoWifi, "No Wi-Fi. Connect to a network and try again.", "curl 6"};
    rig.status.onEvent(failed, rig.now);
    rig.display.lifecycle(InputEvent::Kind::Background);
    rig.display.lifecycle(InputEvent::Kind::Foreground);
    rig.app.step(0);
    rig.app.step(0);
    CHECK(rig.sync.whenOnline == 1);
}

TEST_CASE("lifecycle: no periodic sync while the reader shows; leaving it restores the interval") {
    Rig rig;
    rig.app.push(std::make_unique<Reading>());
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    rig.app.push(std::make_unique<Reading>());  // a reader's panel (Contents, Notes) is reading too
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    rig.app.pop();
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    rig.app.pop();
    rig.app.step(0);
    CHECK(rig.sync.interval == 10);
}

TEST_CASE("lifecycle: waking with the reader in front keeps the interval off") {
    Rig rig;
    rig.app.push(std::make_unique<Reading>());
    rig.app.step(0);
    rig.display.lifecycle(InputEvent::Kind::Background);
    rig.app.step(0);
    rig.now += 30 * 60'000;
    rig.display.lifecycle(InputEvent::Kind::Foreground);
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    rig.app.pop();
    rig.app.step(0);
    CHECK(rig.sync.interval == 10);
}

TEST_CASE("lifecycle: with Sync every Off, waking never syncs by itself") {
    Rig rig;
    rig.interval = 0;
    SyncEvent failed;
    failed.kind = SyncEvent::Kind::SyncFinished;
    failed.error = UserError{ErrorKind::NoWifi, "No Wi-Fi. Connect to a network and try again.", "curl 6"};
    rig.status.onEvent(failed, rig.now);
    rig.display.lifecycle(InputEvent::Kind::Background);
    rig.app.step(0);
    rig.now += 30 * 60'000;
    rig.display.lifecycle(InputEvent::Kind::Foreground);
    rig.app.step(0);
    CHECK(rig.sync.interval == 0);
    CHECK(rig.sync.whenOnline == 0);
    CHECK(rig.sync.syncs == 0);
}
