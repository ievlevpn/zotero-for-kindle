#include <doctest/doctest.h>

#include "docs/render_worker.h"
#include "fake_engine.h"
#include "fake_lipc.h"
#include "fake_nav.h"
#include "fixture_library.h"
#include "golden.h"
#include "screens/contents.h"
#include "screens/book_notes.h"
#include "screens/goto_page.h"
#include "screens/reader.h"
#include "screens/reader_menus.h"
#include "store/db.h"
#include "ui/text.h"

#include <chrono>
#include <filesystem>
#include <thread>

using namespace zk;
using namespace zk::test;

namespace {

struct Rig {
    Db db{Db::open(":memory:")};
    Library lib{db};
    FakeNav nav{lib};
    FakeLipc lipc;
    std::unique_ptr<ReaderScreen> reader;
    explicit Rig(int delayMs = 0) {
        fillFixtureLibrary(lib, 10);
        lipc.props["com.lab126.powerd flIntensity"] = "10";
        reader = std::make_unique<ReaderScreen>(*lib.rowFor("IT000003"), "book.epub", DocType::Epub, [delayMs] {
            return std::make_unique<RenderWorker>([delayMs](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->delayMs = delayMs;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        }, 6, &lipc);
        nav.visible = reader.get();
        reader->onShow(nav);
        waitPage(0);
    }
    bool waitPage(int page) {
        for (int i = 0; i < 400; ++i) {
            reader->onTick(nav);
            if (reader->page() == page && reader->ready()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    void openMenus() {
        nav.damages.clear();
        reader->onGesture(tapAt({618, 700}), nav);
    }
    Gesture drag(GestureType t, Point p) { return Gesture{t, p, {ReaderMenus::sliderRect().x, p.y}}; }
};

}  // namespace

TEST_CASE("reader menus: a middle tap opens them fast; a tap outside closes them") {
    Rig rig;
    rig.openMenus();
    REQUIRE(rig.reader->menusOpen());
    REQUIRE_FALSE(rig.nav.damages.empty());
    for (const auto& d : rig.nav.damages) {
        CHECK(d.waveform == Waveform::Ui);
        CHECK((d.rect == ReaderMenus::topBarRect() || d.rect == ReaderMenus::panelRect()));
    }
    rig.nav.damages.clear();
    rig.reader->onGesture(tapAt({618, 700}), rig.nav);  // the page, between the bars
    CHECK_FALSE(rig.reader->menusOpen());
    for (const auto& d : rig.nav.damages) CHECK(d.waveform == Waveform::Quality);
}

TEST_CASE("reader menus: dragging the slider to the middle shows that page on release") {
    Rig rig;
    rig.openMenus();
    const Rect s = ReaderMenus::sliderRect();
    rig.reader->onGesture(rig.drag(GestureType::DragStart, {s.x + 10, s.y + s.h / 2}), rig.nav);
    rig.reader->onGesture(rig.drag(GestureType::DragMove, {s.x + s.w / 2, s.y + s.h / 2}), rig.nav);
    CHECK(rig.reader->page() == 0);  // only the label moves while dragging
    rig.reader->onGesture(rig.drag(GestureType::DragEnd, {s.x + s.w / 2, s.y + s.h / 2}), rig.nav);
    CHECK(rig.waitPage(50));
}

TEST_CASE("reader menus: Contents jumps to a chapter; Notes shows the book's count") {
    Rig rig;
    rig.openMenus();
    auto* menus = rig.reader->menus();
    REQUIRE(menus);
    CHECK(menus->notesLabel() == "Notes (3)");
    rig.reader->onGesture(tapAt(ReaderMenus::buttonRect(0).center()), rig.nav);  // Contents
    REQUIRE(rig.nav.pushed.size() == 1);
    auto* contents = dynamic_cast<ContentsScreen*>(rig.nav.pushed[0].get());
    REQUIRE(contents);
    contents->onShow(rig.nav);
    contents->onGesture(tapAt(contents->entryRects()[3].center()), rig.nav);
    CHECK(rig.nav.pops == 1);
    CHECK(rig.waitPage(30));
    rig.openMenus();
    rig.reader->onGesture(tapAt(ReaderMenus::buttonRect(1).center()), rig.nav);  // Notes
    REQUIRE(rig.nav.pushed.size() == 2);
    CHECK(dynamic_cast<BookNotesScreen*>(rig.nav.pushed[1].get()));
}

TEST_CASE("reader menus: Light sets the frontlight; Sync refreshes the book's annotations; back leaves") {
    Rig rig;
    rig.openMenus();
    rig.reader->onGesture(tapAt(ReaderMenus::buttonRect(3).center()), rig.nav);  // Light
    REQUIRE(rig.reader->menus()->lightOpen());
    const Rect l = ReaderMenus::lightSliderRect();
    rig.reader->onGesture(tapAt({l.x + l.w, l.y + l.h / 2}), rig.nav);
    CHECK(rig.lipc.sets.back() == "com.lab126.powerd flIntensity 24");
    rig.reader->onGesture(tapAt(ReaderMenus::syncIconRect().center()), rig.nav);  // Sync
    REQUIRE(rig.nav.syncFake.opened.size() == 1);
    CHECK(rig.nav.syncFake.opened[0] == "IT000003/EP000003");
    rig.reader->onGesture(tapAt(ReaderMenus::backRect().center()), rig.nav);
    CHECK(rig.nav.pops == 1);
}

TEST_CASE("reader menus: opening and closing Light or Display redraws both cells, so the frame moves at once") {
    Rig rig;
    rig.openMenus();
    const Rect light = ReaderMenus::buttonRect(3), display = ReaderMenus::buttonRect(2);
    auto redrawn = [&](Rect cell) {
        for (const auto& d : rig.nav.damages)
            if (d.rect.contains(cell.center())) return true;
        return false;
    };
    for (Rect tap : {light, light, display, light, display, display}) {  // open, close, switch both ways
        rig.nav.damages.clear();
        rig.reader->onGesture(tapAt(tap.center()), rig.nav);
        CHECK(redrawn(light));
        CHECK(redrawn(display));
    }
}

TEST_CASE("reader menus match the reviewed golden") {
    if (!std::filesystem::exists("assets/fonts-device/Bookerly-Regular.ttf")) return;
    addFontDir("assets/fonts-device");
    Rig rig;
    for (int p = 1; p <= 12; ++p) {
        rig.reader->turnTo(p);
        REQUIRE(rig.waitPage(p));
    }
    rig.openMenus();
    Canvas c(1236, 1547);
    rig.reader->draw(c);
    test::checkGolden(c, "tests/golden/reader-menus.png");
}

TEST_CASE("reader menus fix: Go to page and the slider while the book re-paginates go there once it has") {
    // Audit B8: both did nothing while the pages were being counted again.
    Rig rig;
    Layout bigger = rig.reader->layout();
    bigger.sizePt = 12;  // 100 pages → 75
    rig.reader->applyLayout(bigger, rig.nav);
    rig.reader->goToPage(50);  // page 51 of 100: the same place in 75 pages is page 38
    CHECK(rig.waitPage(37));
    for (int i = 0; i < 20; ++i) rig.reader->onTick(rig.nav);
    CHECK(rig.reader->page() == 37);
    CHECK(rig.reader->backLabel());  // a jump like any other: Back returns

    Layout smaller = rig.reader->layout();
    smaller.sizePt = 9;  // 75 → 100
    rig.reader->applyLayout(smaller, rig.nav);
    rig.openMenus();
    const Rect s = ReaderMenus::sliderRect();
    rig.reader->onGesture(rig.drag(GestureType::DragStart, {s.x + 10, s.y + s.h / 2}), rig.nav);
    rig.reader->onGesture(rig.drag(GestureType::DragEnd, {s.x + s.w / 2, s.y + s.h / 2}), rig.nav);  // page 38 of 75
    CHECK(rig.waitPage(50));
}

TEST_CASE("reader menus fix: Sync's \"Syncing…\" ends when the book's sync fails, and says why") {
    // Audit B8: only AnnotationsReady ended it, and a failed download never sends one.
    Rig rig;
    rig.openMenus();
    rig.reader->onGesture(tapAt(ReaderMenus::syncIconRect().center()), rig.nav);  // Sync
    REQUIRE(rig.reader->menus()->syncing());
    SyncEvent failed;
    failed.kind = SyncEvent::Kind::DownloadFinished;
    failed.itemKey = "IT000003";
    failed.attachmentKey = "EP000003";
    failed.error = UserError{ErrorKind::NoWifi, "No Wi-Fi.", "test"};
    rig.reader->onSyncEvent(failed, rig.nav);
    CHECK_FALSE(rig.reader->menus()->syncing());
    REQUIRE_FALSE(rig.nav.toasts.empty());
    CHECK(rig.nav.toasts.back() == "No Wi-Fi.");

    // The annotations' pull failing: also said.
    rig.reader->onGesture(tapAt(ReaderMenus::syncIconRect().center()), rig.nav);
    REQUIRE(rig.reader->menus()->syncing());
    SyncEvent ready;
    ready.kind = SyncEvent::Kind::AnnotationsReady;
    ready.attachmentKey = "EP000003";
    ready.error = UserError{ErrorKind::NoWifi, "Zotero can't be reached.", "test"};
    rig.reader->onSyncEvent(ready, rig.nav);
    CHECK_FALSE(rig.reader->menus()->syncing());
    CHECK(rig.nav.toasts.back() == "Zotero can't be reached.");

    // Another book's answer leaves it.
    rig.reader->onGesture(tapAt(ReaderMenus::syncIconRect().center()), rig.nav);
    failed.attachmentKey = "EP000004";
    rig.reader->onSyncEvent(failed, rig.nav);
    CHECK(rig.reader->menus()->syncing());
}

TEST_CASE("reader menus fix: a page from before the re-layout doesn't take Go to page to the old count") {
    // Audit B fix round 1: any Page ended the re-layout, also one posted before it began.
    Rig rig(100);
    rig.reader->onGesture(tapAt({1100, 700}), rig.nav);  // a turn ...
    std::this_thread::sleep_for(std::chrono::milliseconds(150));  // ... its page posted, not yet picked up
    Layout bigger = rig.reader->layout();
    bigger.sizePt = 12;  // 100 pages → 75
    rig.reader->applyLayout(bigger, rig.nav);
    rig.reader->goToPage(50);  // page 51 of 100: page 38 of 75
    rig.reader->onTick(rig.nav);  // the turn's page, laid out as before
    CHECK(rig.waitPage(37));
    for (int i = 0; i < 40; ++i) {
        rig.reader->onTick(rig.nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.reader->page() == 37);
}

TEST_CASE("reader menus fix: Back while the book re-paginates replaces a Go to page asked meanwhile") {
    // Audit B fix round 1: back() left the waiting Go to page in place, which then won.
    Rig rig;
    FakeEngine probe;
    rig.reader->jumpTo(probe.positionOfPage(40));
    REQUIRE(rig.waitPage(40));
    for (int i = 0; i < 20 && rig.reader->turning(); ++i) rig.reader->onTick(rig.nav);
    REQUIRE(rig.reader->backLabel());
    Layout bigger = rig.reader->layout();
    bigger.sizePt = 12;
    rig.reader->applyLayout(bigger, rig.nav);
    rig.reader->goToPage(50);
    rig.reader->onGesture(tapAt(ReaderScreen::backRect().center()), rig.nav);  // Back, to page 1
    CHECK(rig.waitPage(0));
    for (int i = 0; i < 40; ++i) {
        rig.reader->onTick(rig.nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.reader->page() == 0);
}

TEST_CASE("reader menus fix: Sync's \"Syncing…\" ends when Zotero asks to wait, and says until when") {
    // Audit B fix round 1, item 5: chunk A's rate-limit give-up ends OpenBook's pull with a
    // RateLimited error on AnnotationsReady (a file still to fetch: on DownloadFinished).
    Rig rig;
    rig.openMenus();
    rig.reader->onGesture(tapAt(ReaderMenus::syncIconRect().center()), rig.nav);  // Sync
    REQUIRE(rig.reader->menus()->syncing());
    SyncEvent waiting;  // a rate-limit notice while the file waits: still syncing
    waiting.kind = SyncEvent::Kind::DownloadProgress;
    waiting.attachmentKey = "EP000003";
    waiting.error = UserError{ErrorKind::RateLimited, "Zotero asks to wait until 14:05.", "test"};
    rig.reader->onSyncEvent(waiting, rig.nav);
    CHECK(rig.reader->menus()->syncing());
    SyncEvent ready;
    ready.kind = SyncEvent::Kind::AnnotationsReady;
    ready.attachmentKey = "EP000003";
    ready.error = waiting.error;
    rig.reader->onSyncEvent(ready, rig.nav);
    CHECK_FALSE(rig.reader->menus()->syncing());
    CHECK(rig.nav.toasts.back() == "Zotero asks to wait until 14:05.");
}

TEST_CASE("reader menus fix: a corner tap during a re-layout doesn't bookmark where a jump then goes") {
    // Audit B fix round 2: the remembered corner tap outlived Go to page and Back.
    Rig rig;
    Layout bigger = rig.reader->layout();
    bigger.sizePt = 12;
    rig.reader->applyLayout(bigger, rig.nav);
    rig.reader->onGesture(tapAt(ReaderScreen::bookmarkRect().center()), rig.nav);  // the corner, mid re-layout
    rig.reader->goToPage(50);  // then Go to page
    CHECK(rig.waitPage(37));
    for (int i = 0; i < 40; ++i) {
        rig.reader->onTick(rig.nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.lib.bookmarks("EP000003").empty());

    // Back the same way.
    REQUIRE(rig.reader->backLabel());
    Layout smaller = rig.reader->layout();
    smaller.sizePt = 9;
    rig.reader->applyLayout(smaller, rig.nav);
    rig.reader->onGesture(tapAt(ReaderScreen::bookmarkRect().center()), rig.nav);
    rig.reader->onGesture(tapAt(ReaderScreen::backRect().center()), rig.nav);
    CHECK(rig.waitPage(0));
    for (int i = 0; i < 40; ++i) {
        rig.reader->onTick(rig.nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(rig.lib.bookmarks("EP000003").empty());
}

TEST_CASE("reader menus: Zoom area lets user drag a box, pan in 4 directions, and tap Back to full page") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "PDFITM01";
    item.itemType = "journalArticle";
    item.title = "Zoomable Paper";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "PDFATT01";
    att.parentKey = "PDFITM01";
    att.contentType = "application/pdf";
    att.filename = "paper.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    auto row = lib.rowFor("PDFITM01");
    REQUIRE(row);

    FakeNav nav(lib);
    auto reader = std::make_unique<ReaderScreen>(
        *row, "/fake.pdf", DocType::Pdf,
        []() {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 5;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        },
        6);
    reader->onShow(nav);
    for (int i = 0; i < 40 && !reader->ready(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    REQUIRE(reader->ready());

    // Open menus and tap "Zoom area" (replaces Sync in bottom bar; Sync moved to top bar next to Contents).
    reader->onGesture(tapAt({600, 700}), nav);
    REQUIRE(reader->menusOpen());
    CHECK(reader->menus()->buttonCount() == 7);
    reader->onGesture(tapAt(ReaderMenus::zoomAreaRect().center()), nav);
    CHECK_FALSE(reader->menusOpen());
    CHECK(reader->zoomArmed());
    CHECK(reader->dragsAtOnce());

    // Drag a box across the top-left quadrant -> zooms in.
    const Point from{100, 100}, to{500, 600};
    reader->onGesture(Gesture{GestureType::DragStart, from, from}, nav);
    reader->onGesture(Gesture{GestureType::DragMove, to, from}, nav);
    reader->onGesture(Gesture{GestureType::DragEnd, to, from}, nav);
    CHECK_FALSE(reader->zoomArmed());
    REQUIRE(reader->isZoomed());
    const Layout z0 = reader->layout();
    CHECK(z0.zoomX1 - z0.zoomX0 < 0.6f);
    CHECK(z0.zoomY1 - z0.zoomY0 < 0.6f);

    // Wait for zoomed render to land.
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    CHECK(reader->page() == 0);

    // Swipe Left pans right; Swipe Up pans down; Swipe Right pans left; Swipe Down pans up — stays on page 0!
    reader->onGesture(Gesture{GestureType::Swipe, {800, 600}, {300, 600}, Direction::Left}, nav);
    CHECK(reader->layout().zoomX0 > z0.zoomX0);
    CHECK(reader->page() == 0);

    const float afterLeftX0 = reader->layout().zoomX0;
    reader->onGesture(Gesture{GestureType::Swipe, {600, 900}, {600, 300}, Direction::Up}, nav);
    CHECK(reader->layout().zoomY0 > z0.zoomY0);
    CHECK(reader->layout().zoomX0 == doctest::Approx(afterLeftX0));

    const float afterUpY0 = reader->layout().zoomY0;
    reader->onGesture(Gesture{GestureType::Swipe, {300, 600}, {800, 600}, Direction::Right}, nav);
    CHECK(reader->layout().zoomX0 < afterLeftX0);

    reader->onGesture(Gesture{GestureType::Swipe, {600, 300}, {600, 900}, Direction::Down}, nav);
    CHECK(reader->layout().zoomY0 < afterUpY0);

    // Edge-swipe page turning in zoom mode: once at an edge, swiping further advances/retreats page
    // while preserving the zoom box size at the natural entry edge of the new page.
    auto waitPage = [&](int want) {
        for (int i = 0; i < 60; ++i) {
            if (reader->page() == want && !reader->turning()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        return reader->page() == want && !reader->turning();
    };
    const float zw = reader->layout().zoomX1 - reader->layout().zoomX0;
    const float zh = reader->layout().zoomY1 - reader->layout().zoomY0;
    // Pan right until hitting the right edge on page 0.
    for (int i = 0; i < 6 && reader->layout().zoomX1 < 0.999f; ++i)
        reader->onGesture(Gesture{GestureType::Swipe, {300, 600}, {800, 600}, Direction::Left}, nav);
    REQUIRE(reader->layout().zoomX1 == doctest::Approx(1.0f).epsilon(0.001f));
    CHECK(reader->page() == 0);
    // One more Swipe Left at right edge -> advances to page 1 at top-left, staying zoomed!
    reader->onGesture(Gesture{GestureType::Swipe, {300, 600}, {800, 600}, Direction::Left}, nav);
    REQUIRE(waitPage(1));
    CHECK(reader->isZoomed());
    CHECK(reader->layout().zoomX0 == doctest::Approx(0.0f).epsilon(0.001f));
    CHECK(reader->layout().zoomY0 == doctest::Approx(0.0f).epsilon(0.001f));
    CHECK(reader->layout().zoomX1 - reader->layout().zoomX0 == doctest::Approx(zw).epsilon(0.001f));
    CHECK(reader->layout().zoomY1 - reader->layout().zoomY0 == doctest::Approx(zh).epsilon(0.001f));
    // Swipe Right at left edge of page 1 -> returns to page 0 at bottom-right!
    reader->onGesture(Gesture{GestureType::Swipe, {800, 600}, {300, 600}, Direction::Right}, nav);
    REQUIRE(waitPage(0));
    CHECK(reader->isZoomed());
    CHECK(reader->layout().zoomX1 == doctest::Approx(1.0f).epsilon(0.001f));
    CHECK(reader->layout().zoomY1 == doctest::Approx(1.0f).epsilon(0.001f));
    // Now at bottom-right of page 0: Swipe Up at bottom edge -> page 1 keeping x0..x1 at top (y0 = 0)!
    const float keptX0 = reader->layout().zoomX0;
    reader->onGesture(Gesture{GestureType::Swipe, {600, 300}, {600, 900}, Direction::Up}, nav);
    REQUIRE(waitPage(1));
    CHECK(reader->isZoomed());
    CHECK(reader->layout().zoomX0 == doctest::Approx(keptX0).epsilon(0.001f));
    CHECK(reader->layout().zoomY0 == doctest::Approx(0.0f).epsilon(0.001f));
    // Swipe Down at top edge of page 1 -> returns to page 0 keeping x0..x1 at bottom (y1 = 1)!
    reader->onGesture(Gesture{GestureType::Swipe, {600, 900}, {600, 300}, Direction::Down}, nav);
    REQUIRE(waitPage(0));
    CHECK(reader->isZoomed());
    CHECK(reader->layout().zoomX0 == doctest::Approx(keptX0).epsilon(0.001f));
    CHECK(reader->layout().zoomY1 == doctest::Approx(1.0f).epsilon(0.001f));

    // Tap "‹ Back to full page" pill (including padded hit area just outside the visual pill) -> exits zoom cleanly.
    const Rect zr = ReaderScreen::zoomResetRect();
    const Rect hit = ReaderScreen::zoomResetHitRect();
    CHECK(hit.h > zr.h);
    reader->onGesture(tapAt({zr.x + zr.w / 2, zr.y + zr.h + 10}), nav);
    CHECK_FALSE(reader->isZoomed());
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    CHECK(reader->page() == 0);

    // Zoom in again, open menus, and verify the bottom-bar Zoom button exits zoom ("Full page").
    reader->zoomArea(nav);
    reader->onGesture(Gesture{GestureType::DragStart, from, from}, nav);
    reader->onGesture(Gesture{GestureType::DragMove, to, from}, nav);
    reader->onGesture(Gesture{GestureType::DragEnd, to, from}, nav);
    REQUIRE(reader->isZoomed());
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    // Pen tap on the zoom reset pill acts as a tap (not ink) even when pen writes on PDFs.
    CHECK_FALSE(reader->onPen(PenEvent{PenEvent::Type::Down, zr.center(), 100}, nav));
    // Menus bottom-bar Zoom cell also exits zoom cleanly.
    reader->onGesture(tapAt({600, 700}), nav);
    REQUIRE(reader->menusOpen());
    reader->onGesture(tapAt(ReaderMenus::zoomAreaRect().center()), nav);
    CHECK_FALSE(reader->menusOpen());
    CHECK_FALSE(reader->isZoomed());
}

TEST_CASE("reader fullscreen: stays fullscreen when menus open (no shift) and hides zoom reset pill") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "FS000001";
    item.itemType = "journalArticle";
    item.title = "Fullscreen Paper";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "FSATT001";
    att.parentKey = "FS000001";
    att.contentType = "application/pdf";
    att.filename = "paper.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    auto row = lib.rowFor("FS000001");
    REQUIRE(row);

    FakeNav nav(lib);
    nav.device().set("fullscreenReading", "1");

    auto reader = std::make_unique<ReaderScreen>(
        *row, "/fake.pdf", DocType::Pdf,
        []() {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 3;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        },
        6);
    reader->onShow(nav);
    for (int i = 0; i < 40 && !reader->ready(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    REQUIRE(reader->ready());

    // Fullscreen stays active while reading AND while menus are open (avoids Kindle WM shifting the window).
    CHECK(reader->wantsFullscreen());
    reader->onGesture(tapAt({600, 700}), nav);
    REQUIRE(reader->menusOpen());
    CHECK(reader->wantsFullscreen());

    // Closing menus keeps fullscreen active without any layout/window jump.
    reader->onGesture(tapAt({600, 700}), nav);
    CHECK_FALSE(reader->menusOpen());
    CHECK(reader->wantsFullscreen());

    // In fullscreen zoom mode, the floating "‹ Back to full page" pill is hidden over the page.
    reader->zoomArea(nav);
    const Point from{200, 300}, to{600, 700};
    reader->onGesture(Gesture{GestureType::DragStart, from, from}, nav);
    reader->onGesture(Gesture{GestureType::DragMove, to, from}, nav);
    reader->onGesture(Gesture{GestureType::DragEnd, to, from}, nav);
    REQUIRE(reader->isZoomed());
    CHECK_FALSE(reader->zoomResetShown());
}

TEST_CASE("reader menus: PDF Display offers Contrast and scales menu chrome with UI scale") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "DC000001";
    item.itemType = "journalArticle";
    item.title = "Contrast Paper";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "DCATT001";
    att.parentKey = "DC000001";
    att.contentType = "application/pdf";
    att.filename = "paper.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    auto row = lib.rowFor("DC000001");
    REQUIRE(row);

    FakeNav nav(lib);
    nav.scale = 1.2;
    auto reader = std::make_unique<ReaderScreen>(
        *row, "/fake.pdf", DocType::Pdf,
        []() {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 3;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        },
        6);
    reader->onShow(nav);
    for (int i = 0; i < 40 && !reader->ready(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    REQUIRE(reader->ready());
    const int nativeW = reader->layout().width;

    // Open menus -> menus capture nav.uiScale() == 1.2 while the PDF stays native width.
    reader->onGesture(tapAt({600, 700}), nav);
    REQUIRE(reader->menusOpen());
    CHECK(reader->menus()->uiScale() == doctest::Approx(1.2));

    // Compute scaled device-pixel position of Display cell and tap it.
    const Metrics prev = metrics();
    Metrics scaled = prev;
    scaled.width = static_cast<int>(std::lround(prev.width / 1.2));
    scaled.height = static_cast<int>(std::lround(prev.height / 1.2));
    setMetrics(scaled);
    const Point dispCellMenu = reader->menus()->cell(2).center();
    const Point darkContrastMenu = reader->menus()->pdfContrastRect(3).center();
    setMetrics(prev);

    const Point dispCellDev{static_cast<int>(std::lround(dispCellMenu.x * 1.2)),
                            static_cast<int>(std::lround(dispCellMenu.y * 1.2))};
    reader->onGesture(tapAt(dispCellDev), nav);
    REQUIRE(reader->menus()->displayOpen());

    const Point darkContrastDev{static_cast<int>(std::lround(darkContrastMenu.x * 1.2)),
                                static_cast<int>(std::lround(darkContrastMenu.y * 1.2))};
    reader->onGesture(tapAt(darkContrastDev), nav);
    CHECK(reader->layout().pdfContrast == 3);
    CHECK(nav.device().get("pdfContrast").value_or("") == "3");
    // Reader layout width must remain 1:1 native (never shrunk by menu scale).
    CHECK(reader->layout().width == nativeW);

    // Drawing scaled menus completes cleanly and restores native metrics.
    Canvas c(prev.width, prev.height);
    reader->draw(c);
    CHECK(metrics().width == prev.width);
    CHECK(metrics().height == prev.height);

    // Live pdfContrast change via onShow() (e.g. returning from Settings) takes effect immediately.
    nav.device().set("pdfContrast", "1");
    reader->onShow(nav);
    CHECK(reader->layout().pdfContrast == 1);

    // Display panel (pure page appearance) and Pen & Highlight panel (separate top-bar icon) must
    // fit cleanly without overlapping the top bar, even on Colorsoft Landscape with a pen.
    reader->onPen(PenEvent{PenEvent::Type::Near, {500, 500}}, nav);
    REQUIRE(reader->penSeen());
    nav.scale = 1.0;
    Metrics csLand = prev;
    csLand.width = 1648;
    csLand.height = 1236;
    csLand.colorPanel = true;
    ScopedMetrics mLand(csLand);
    nav.caps.panel = true;
    nav.caps.on = true;
    reader->onResize(nav);
    const Rect dispBounds = reader->menus()->displayPanelBounds();
    CHECK(dispBounds.y >= ReaderMenus::topBarRect().h);
    CHECK(ReaderMenus::pdfViewRect(0).y + ReaderMenus::pdfViewRect(0).h <= ReaderMenus::pdfContrastRect(0).y);
    CHECK(ReaderMenus::pdfContrastRect(0).y + ReaderMenus::pdfContrastRect(0).h <=
          reader->menus()->displayOrientationRect(0).y);
    CHECK(reader->menus()->displayOrientationRect(0).y + reader->menus()->displayOrientationRect(0).h <=
          reader->menus()->displayColorRect(0).y);

    // Tapping the top-bar Pen icon switches from Display to the unified Pen & Highlight panel.
    REQUIRE(reader->menus()->showsPenOptions());
    reader->onGesture(tapAt(ReaderMenus::penIconRect().center()), nav);
    REQUIRE(reader->menus()->penOpen());
    CHECK_FALSE(reader->menus()->displayOpen());
    const Rect penBounds = reader->menus()->penPanelBounds();
    CHECK(penBounds.y >= ReaderMenus::topBarRect().h);
    CHECK(reader->menus()->penRect(0).y + reader->menus()->penRect(0).h <=
          reader->menus()->penButtonRect(0).y);
    CHECK(reader->menus()->penButtonRect(0).y + reader->menus()->penButtonRect(0).h <=
          reader->menus()->penHighlightDot(0).y);
    CHECK(reader->menus()->penHighlightDot(0).y + reader->menus()->penHighlightDot(0).h <=
          reader->menus()->penWidthRect(0).y);
    CHECK(reader->menus()->penWidthRect(0).y + reader->menus()->penWidthRect(0).h <=
          reader->menus()->penInkDot(0).y);

    // Every control in Pen & Highlight works and keeps the panel open.
    // PDF order: 0 Write, 1 Tap, 2 Highlight, 3 Underline.
    reader->onGesture(tapAt(reader->menus()->penButtonRect(2).center()), nav);
    CHECK(reader->penButtonHighlights());
    CHECK(reader->menus()->penOpen());
    reader->onGesture(tapAt(reader->menus()->penHighlightDot(1).center()), nav);
    CHECK(reader->highlightColour() == "#ff6666");
    reader->onGesture(tapAt(reader->menus()->penRect(1).center()), nav);
    CHECK_FALSE(reader->penWrites());
    reader->onGesture(tapAt(reader->menus()->penRect(3).center()), nav);
    CHECK(reader->penAction() == ReaderScreen::PenAction::Underline);
    reader->onGesture(tapAt(reader->menus()->penWidthRect(2).center()), nav);
    CHECK(reader->penWidth() == 2);
    reader->onGesture(tapAt(reader->menus()->penInkDot(4).center()), nav);
    CHECK(reader->inkColour() == "#2ea8e5");
    CHECK(reader->menus()->penOpen());

    Canvas landCanvas(csLand.width, csLand.height);
    reader->draw(landCanvas);

    // Opening Display closes the Pen & Highlight panel.
    reader->onGesture(tapAt(reader->menus()->cell(2).center()), nav);
    CHECK(reader->menus()->displayOpen());
    CHECK_FALSE(reader->menus()->penOpen());
}

TEST_CASE("reader bottom bar: tapping page counter (footer or menus panel) opens Go to page and jumps") {
    Rig rig;  // 100-page EPUB on PW5

    // 1. Quiet reading footer (no pen/scratch): page counter at far right; tapping opens GoToPageScreen.
    const Rect pcr = rig.reader->pageCounterRect();
    CHECK(pcr.x >= ReaderScreen::backRect().x + ReaderScreen::backRect().w);
    rig.reader->onGesture(tapAt(pcr.center()), rig.nav);
    REQUIRE(rig.nav.pushed.size() == 1);
    auto* go1 = dynamic_cast<GoToPageScreen*>(rig.nav.pushed.back().get());
    REQUIRE(go1 != nullptr);
    go1->onGesture(tapAt(GoToPageScreen::keyRect("2").center()), rig.nav);
    go1->onGesture(tapAt(GoToPageScreen::keyRect("5").center()), rig.nav);
    go1->onGesture(tapAt(GoToPageScreen::keyRect("Go").center()), rig.nav);
    CHECK(rig.waitPage(24));
    CHECK(rig.reader->backLabel().has_value());

    // 2. Menus bottom panel: tapping pageLabelRect() opens GoToPageScreen, closes menus, and jumps.
    rig.nav.pushed.clear();
    rig.reader->onGesture(tapAt({600, 700}), rig.nav);  // open menus
    REQUIRE(rig.reader->menusOpen());
    const Rect plr = ReaderMenus::pageLabelRect();
    CHECK(plr.y + plr.h <= ReaderMenus::sliderHitRect().y);
    rig.reader->onGesture(tapAt(plr.center()), rig.nav);
    REQUIRE(rig.nav.pushed.size() == 1);
    auto* go2 = dynamic_cast<GoToPageScreen*>(rig.nav.pushed.back().get());
    REQUIRE(go2 != nullptr);
    go2->onGesture(tapAt(GoToPageScreen::keyRect("7").center()), rig.nav);
    go2->onGesture(tapAt(GoToPageScreen::keyRect("0").center()), rig.nav);
    go2->onGesture(tapAt(GoToPageScreen::keyRect("Go").center()), rig.nav);
    CHECK_FALSE(rig.reader->menusOpen());
    CHECK(rig.waitPage(69));

    // 3. PDF on Scribe (with Scratch + colour chips): page counter is centered, cleanly left of the
    // grouped writing tools (colour dots directly next to Scratch).
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "PDFGO001";
    item.itemType = "journalArticle";
    item.title = "Go To Page PDF";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "PDFGOATT";
    att.parentKey = "PDFGO001";
    att.contentType = "application/pdf";
    att.filename = "paper.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    auto row = lib.rowFor("PDFGO001");
    REQUIRE(row);
    FakeNav nav(lib);
    nav.device().set("penOnKindle", "1");
    auto pdf = std::make_unique<ReaderScreen>(
        *row, "/fake.pdf", DocType::Pdf,
        []() {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 40;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        },
        6);
    pdf->onShow(nav);
    for (int i = 0; i < 40 && !pdf->ready(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        pdf->onTick(nav);
    }
    REQUIRE(pdf->ready());
    pdf->onPen(PenEvent{PenEvent::Type::Leave, {100, 100}}, nav);
    nav.now += 5000;
    REQUIRE(pdf->penControls());
    REQUIRE(pdf->scribbleControls());
    const Rect pdfPcr = pdf->pageCounterRect();
    CHECK(pdfPcr.x + pdfPcr.w <= pdf->colourChipRect().x);
    CHECK(pdf->colourChipRect().x + pdf->colourChipRect().w <= pdf->scratchRect().x);
    CHECK(std::abs(pdfPcr.center().x - kScribe.width / 2) <= 2);

    // Palm-guarded finger tap holds for kPalmTurnWaitMs, then opens GoToPageScreen.
    Gesture fingerTap = tapAt(pdfPcr.center());
    fingerTap.finger = 1;
    pdf->onGesture(fingerTap, nav);
    CHECK(nav.pushed.empty());
    nav.now += 300;
    pdf->onTick(nav);
    REQUIRE(nav.pushed.size() == 1);
    auto* goPdf = dynamic_cast<GoToPageScreen*>(nav.pushed.back().get());
    REQUIRE(goPdf != nullptr);
    goPdf->onGesture(tapAt(GoToPageScreen::keyRect("1").center()), nav);
    goPdf->onGesture(tapAt(GoToPageScreen::keyRect("2").center()), nav);
    goPdf->onGesture(tapAt(GoToPageScreen::keyRect("Go").center()), nav);
    for (int i = 0; i < 40 && pdf->page() != 11; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        pdf->onTick(nav);
    }
    CHECK(pdf->page() == 11);
}
