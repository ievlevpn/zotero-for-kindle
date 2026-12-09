// Plan 5 Task 8: tapping a highlight in the reader (or long-pressing it in Book Notes) to
// recolour it, edit its comment or delete it.

#include <doctest/doctest.h>

#include "docs/render_worker.h"
#include "fake_engine.h"
#include "fake_nav.h"
#include "fixture_library.h"
#include "golden.h"
#include "screens/annotation_bar.h"
#include "screens/book_notes.h"
#include "screens/reader.h"
#include "store/db.h"
#include "ui/text.h"

#include <chrono>
#include <thread>

using namespace zk;
using namespace zk::test;

namespace {

constexpr Point kOnBox{400, 225};  // FakeEngine draws a page's annotations at {100, 200, 600, 50}

struct Rig {
    Db db{Db::open(":memory:")};
    Library lib{db};
    FakeNav nav{lib};
    std::unique_ptr<ReaderScreen> reader;

    explicit Rig(int64_t version = 5) {
        addFontDir("assets/fonts-device");
        fillFixtureLibrary(lib, 10);
        for (auto& a : lib.annotationsFor("EP000003")) lib.removeObject("annotation", a.key);
        AnnotationRecord a;
        a.key = "EDITME01";
        a.parentKey = "EP000003";
        a.type = "highlight";
        a.text = "a passage";
        a.color = "#ffd400";
        a.pageLabel = "0";  // the fake engine's page
        a.version = version;
        lib.upsertAnnotation(a);
        reader = std::make_unique<ReaderScreen>(*lib.rowFor("IT000003"), "book.epub", DocType::Epub, [] {
            return std::make_unique<RenderWorker>([](DocType) { return std::unique_ptr<DocumentEngine>(std::make_unique<FakeEngine>()); });
        }, 6);
        nav.visible = reader.get();
        reader->onShow(nav);
        REQUIRE(waitFor([&] { return reader->ready() && !reader->highlights().empty(); }));
    }
    bool waitFor(const std::function<bool()>& done) {
        for (int i = 0; i < 400; ++i) {
            reader->onTick(nav);
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    void tap(Point p) { reader->onGesture(tapAt(p), nav); }
    AnnotationEditor* editor() { return reader->annotationEditor(); }
};

}  // namespace

TEST_CASE("annotation edit: a tap on a highlight opens the edit bar for it, not the menus") {
    Rig rig;
    rig.nav.damages.clear();
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->key() == "EDITME01");
    CHECK_FALSE(rig.reader->menusOpen());
    CHECK(rig.editor()->bar().mode() == AnnotationBar::Mode::Edit);
    CHECK(rig.editor()->bar().colour() == "#ffd400");
    bool ui = false;
    for (const auto& d : rig.nav.damages) ui |= d.waveform == Waveform::Ui && d.rect == rig.editor()->rect();
    CHECK(ui);
    // A tap in the middle away from highlights still opens the menus.
    rig.tap({600, 900});
    CHECK_FALSE(rig.editor());
    rig.tap({600, 900});
    CHECK(rig.reader->menusOpen());
}

TEST_CASE("annotation edit: a colour dot recolours the highlight at once and marks it to be sent") {
    Rig rig;
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    rig.tap(rig.editor()->bar().dotRect(3).center());  // Blue
    auto a = rig.lib.annotation("EDITME01");
    CHECK(a->color == "#2ea8e5");
    CHECK(a->dirty);
    CHECK(a->version == 5);
    REQUIRE(rig.editor());  // stays open for more changes
    CHECK(rig.editor()->bar().colour() == "#2ea8e5");
    REQUIRE(rig.waitFor([&] { return !rig.reader->highlights().empty() && rig.reader->highlights()[0].shade == shadeOf("#2ea8e5"); }));
}

TEST_CASE("annotation edit: Comment edits the comment with the keyboard") {
    Rig rig;
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Comment
    CHECK(rig.reader->wantsKeyboard());
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "see chapter 3"}, rig.nav);
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    auto a = rig.lib.annotation("EDITME01");
    CHECK(a->comment == "see chapter 3");
    CHECK(a->dirty);
    CHECK_FALSE(rig.editor());
    CHECK_FALSE(rig.reader->wantsKeyboard());
}

TEST_CASE("annotation edit: Delete asks first; Cancel keeps the highlight") {
    Rig rig;
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(2).center());  // Delete
    REQUIRE(rig.editor());
    CHECK(rig.editor()->confirming());
    rig.tap(rig.editor()->confirmRect(1).center());  // Cancel
    REQUIRE(rig.editor());
    CHECK_FALSE(rig.editor()->confirming());
    CHECK(rig.lib.annotation("EDITME01"));
    CHECK_FALSE(rig.lib.annotation("EDITME01")->dirty);
}

TEST_CASE("annotation edit: Convert switches highlight <-> underline in place and marks dirty") {
    Rig rig;
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->bar().buttonCount() == 3);
    CHECK(rig.editor()->bar().convertLabel() == "To underline");

    // Highlight -> Underline
    rig.tap(rig.editor()->bar().buttonRect(1).center());
    REQUIRE(rig.editor());  // bar stays open for further edits (same as picking colour)
    CHECK(rig.editor()->bar().convertLabel() == "To highlight");
    auto a = rig.lib.annotation("EDITME01");
    REQUIRE(a);
    CHECK(a->type == "underline");
    CHECK(a->dirty);
    REQUIRE(rig.waitFor([&] {
        return rig.reader->highlights().size() == 1 && rig.reader->highlights()[0].underline;
    }));

    // Underline -> Highlight
    rig.tap(rig.editor()->bar().buttonRect(1).center());
    REQUIRE(rig.editor());
    CHECK(rig.editor()->bar().convertLabel() == "To underline");
    a = rig.lib.annotation("EDITME01");
    REQUIRE(a);
    CHECK(a->type == "highlight");
    REQUIRE(rig.waitFor([&] {
        return rig.reader->highlights().size() == 1 && !rig.reader->highlights()[0].underline;
    }));
}

TEST_CASE("annotation edit: deleting a synced highlight leaves a tombstone to send and clears the page") {
    Rig rig;
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(2).center());
    rig.nav.damages.clear();
    rig.tap(rig.editor()->confirmRect(0).center());  // Delete
    CHECK_FALSE(rig.editor());
    REQUIRE(rig.lib.pendingDeletions().size() == 1);
    CHECK(rig.lib.pendingDeletions()[0].key == "EDITME01");
    CHECK(rig.lib.annotationsFor("EP000003").empty());
    bool quality = false;
    for (const auto& d : rig.nav.damages) quality |= d.waveform == Waveform::Quality && d.rect == ReaderScreen::pageArea();
    CHECK(quality);
    REQUIRE(rig.waitFor([&] { return rig.reader->highlights().empty(); }));
}

TEST_CASE("annotation edit: deleting a highlight that was never sent removes it") {
    Rig rig(0);
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(2).center());
    rig.tap(rig.editor()->confirmRect(0).center());
    CHECK_FALSE(rig.lib.annotation("EDITME01"));
    CHECK(rig.lib.pendingDeletions().empty());
}

TEST_CASE("annotation edit: page-edge taps still turn pages over a highlight") {
    Rig rig;
    rig.tap({1150, 225});
    CHECK_FALSE(rig.editor());
    REQUIRE(rig.waitFor([&] { return rig.reader->page() == 1; }));
}

TEST_CASE("annotation edit: Book Notes rows offer the same actions on long-press") {
    Rig rig;
    BookNotesScreen notes(*rig.lib.rowFor("IT000003"), nullptr);
    rig.nav.visible = &notes;
    notes.onShow(rig.nav);
    REQUIRE(notes.rowRects().size() == 1);
    const Point row = notes.rowRects()[0].center();
    notes.onGesture(Gesture{GestureType::LongPress, row, row}, rig.nav);
    REQUIRE(notes.annotationEditor());
    notes.onGesture(tapAt(notes.annotationEditor()->bar().dotRect(2).center()), rig.nav);  // Green
    CHECK(rig.lib.annotation("EDITME01")->color == "#5fb236");
    notes.onGesture(tapAt(notes.annotationEditor()->bar().buttonRect(2).center()), rig.nav);
    notes.onGesture(tapAt(notes.annotationEditor()->confirmRect(0).center()), rig.nav);
    CHECK_FALSE(notes.annotationEditor());
    CHECK(notes.rowRects().empty());
    CHECK(rig.lib.pendingDeletions().size() == 1);
}

TEST_CASE("annotation edit bar matches the reviewed golden") {
    Rig rig;
    rig.reader->turnTo(99);
    REQUIRE(rig.waitFor([&] { return rig.reader->page() == 99; }));
    AnnotationRecord a = *rig.lib.annotation("EDITME01");
    a.pageLabel = "99";
    rig.lib.upsertAnnotation(a);
    SyncEvent ready;
    ready.kind = SyncEvent::Kind::AnnotationsReady;
    ready.attachmentKey = "EP000003";
    rig.reader->onSyncEvent(ready, rig.nav);
    REQUIRE(rig.waitFor([&] { return !rig.reader->highlights().empty(); }));
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    Canvas c(1236, 1547);
    rig.reader->draw(c);
    checkGolden(c, "tests/golden/annotation-edit.png");
}

TEST_CASE("annotation edit: a swipe while typing a comment keeps it open, the page put and the keyboard up") {
    Rig rig;
    const int page = rig.reader->page();
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Comment
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "half typed"}, rig.nav);
    rig.reader->onGesture(swipe(Direction::Left), rig.nav);
    rig.reader->onGesture(Gesture{GestureType::LongPress, {600, 700}, {600, 700}}, rig.nav);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->commenting());
    CHECK(rig.reader->page() == page);
    CHECK(rig.nav.keyboardFake.shown);
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    CHECK(rig.lib.annotation("EDITME01")->comment == "half typed");
    CHECK_FALSE(rig.nav.keyboardFake.shown);
}

TEST_CASE("annotation edit: Book Notes — a swipe while typing a comment keeps it open with the keyboard") {
    Rig rig;
    BookNotesScreen notes(*rig.lib.rowFor("IT000003"), nullptr);
    rig.nav.visible = &notes;
    notes.onShow(rig.nav);
    const Point row = notes.rowRects()[0].center();
    notes.onGesture(Gesture{GestureType::LongPress, row, row}, rig.nav);
    notes.onGesture(tapAt(notes.annotationEditor()->bar().buttonRect(0).center()), rig.nav);  // Comment
    notes.onKey(KeyEvent{KeyEvent::Code::Text, "typed"}, rig.nav);
    notes.onGesture(swipe(Direction::Up), rig.nav);
    REQUIRE(notes.annotationEditor());
    CHECK(notes.annotationEditor()->commenting());
    CHECK(rig.nav.keyboardFake.shown);
    notes.onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    CHECK(rig.lib.annotation("EDITME01")->comment == "typed");
    CHECK_FALSE(rig.nav.keyboardFake.shown);
}

TEST_CASE("annotation edit: the comment opens with what a sync brought meanwhile") {
    Rig rig;
    rig.tap(kOnBox);
    auto a = *rig.lib.annotation("EDITME01");
    a.comment = "written on the computer";
    a.version = 6;
    rig.lib.upsertAnnotation(a);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Comment
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "!"}, rig.nav);
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    CHECK(rig.lib.annotation("EDITME01")->comment == "written on the computer!");
}

TEST_CASE("annotation edit: a tap outside the comment box saves what was typed") {
    Rig rig;
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Comment
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "typed"}, rig.nav);
    rig.tap({600, 100});
    auto a = rig.lib.annotation("EDITME01");
    CHECK(a->comment == "typed");
    CHECK(a->dirty);
    CHECK_FALSE(rig.editor());
    CHECK_FALSE(rig.nav.keyboardFake.shown);
    CHECK(rig.nav.syncFake.pushes > 0);
}

TEST_CASE("annotation edit: a comment left as it was saves nothing (Return or a tap outside)") {
    Rig rig;
    REQUIRE_FALSE(rig.lib.annotation("EDITME01")->dirty);
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Comment
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    CHECK_FALSE(rig.lib.annotation("EDITME01")->dirty);
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "x"}, rig.nav);
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Backspace, ""}, rig.nav);
    rig.tap({600, 100});
    CHECK_FALSE(rig.lib.annotation("EDITME01")->dirty);
}

TEST_CASE("annotation edit: commented highlight shows superscript dot, inline comment preview, swipe paging, and tap-to-edit") {
    Rig rig;
    // Initially no comment: no comment dot, no inline preview rect.
    REQUIRE(rig.reader->highlights().size() == 1);
    CHECK_FALSE(rig.reader->highlights()[0].hasComment);
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->bar().commentPreviewRect().empty());
    const int bareHeight = rig.editor()->bar().rect().h;
    rig.tap({600, 1200});  // close

    // Add a multi-page comment to the highlight.
    auto a = *rig.lib.annotation("EDITME01");
    a.comment.clear();
    for (int i = 0; i < 24; ++i) a.comment += "Compare this assumption with Theorem 3.2 in Kallenberg. ";
    rig.lib.upsertAnnotation(a);
    SyncEvent ready;
    ready.kind = SyncEvent::Kind::AnnotationsReady;
    ready.attachmentKey = "EP000003";
    rig.reader->onSyncEvent(ready, rig.nav);
    REQUIRE(rig.waitFor([&] { return !rig.reader->highlights().empty() && rig.reader->highlights()[0].hasComment; }));

    // Rendering draws the superscript dot at the top-right end of the highlight box.
    Canvas c(1236, 1547);
    rig.reader->draw(c);
    cairo_surface_flush(c.surface());
    const auto* px = reinterpret_cast<const uint32_t*>(cairo_image_surface_get_data(c.surface()));
    const int stride = cairo_image_surface_get_stride(c.surface()) / 4;
    // Highlight box is {100, 200, 600, 50}; dot centre is at (703, 204).
    const uint32_t dotPixel = px[204 * stride + 703] & 0xff;
    CHECK(dotPixel < 60);  // dark ink dot

    // Tapping the highlight opens the Editorial Card with inline comment preview & pagination.
    rig.tap(kOnBox);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->bar().rect().h > bareHeight);
    CHECK_FALSE(rig.editor()->bar().commentPreviewRect().empty());
    CHECK(rig.editor()->bar().commentPages() > 1);
    CHECK(rig.editor()->bar().commentPage() == 0);

    // Swiping left on the card flips to page 2 without closing the editor.
    const Point cardMid = rig.editor()->bar().rect().center();
    rig.reader->onGesture(Gesture{GestureType::Swipe, {cardMid.x - 150, cardMid.y}, cardMid, Direction::Left}, rig.nav);
    REQUIRE(rig.editor());
    CHECK(rig.editor()->bar().commentPage() == 1);

    // Tapping the comment preview itself opens the comment editor directly.
    rig.tap(rig.editor()->bar().commentPreviewRect().center());
    REQUIRE(rig.editor());
    CHECK(rig.editor()->commenting());
}

TEST_CASE("annotation edit: comment box supports cursor movement, double-tap word select, and drag selection") {
    Rig rig;
    auto a = *rig.lib.annotation("EDITME01");
    a.comment = "hello world again";
    rig.lib.upsertAnnotation(a);
    rig.tap(kOnBox);
    rig.tap(rig.editor()->bar().buttonRect(0).center());  // Edit note
    REQUIRE(rig.editor()->commenting());
    const Rect box = rig.editor()->rect();
    CHECK(rig.reader->dragsAtOnceFrom(box.center()));

    // Double-tap on the first word ("hello") selects it, then typing replaces only that word.
    const Point onHello{box.x + 65, box.y + 105};
    rig.reader->onGesture(Gesture{GestureType::Tap, onHello, onHello, Direction::None, 100}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::Tap, onHello, onHello, Direction::None, 250}, rig.nav);
    CHECK(rig.editor()->commentField().hasSelection());
    CHECK(rig.editor()->commentField().selectedText() == "hello");
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Text, "hi"}, rig.nav);
    CHECK(rig.editor()->commentField().text() == "hi world again");

    // Drag across the start of the text and press Backspace to delete the selection.
    const Point dragStart{box.x + 30, box.y + 105};
    const Point dragEnd{box.x + 150, box.y + 105};
    rig.reader->onGesture(Gesture{GestureType::DragStart, dragEnd, dragStart}, rig.nav);
    rig.reader->onGesture(Gesture{GestureType::DragEnd, dragEnd, dragStart}, rig.nav);
    CHECK(rig.editor()->commentField().hasSelection());
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Backspace, ""}, rig.nav);
    CHECK_FALSE(rig.editor()->commentField().hasSelection());
    CHECK(rig.editor()->commentField().text().size() < std::string("hi world again").size());

    // Save via Return persists the edited comment.
    const std::string finalComment = rig.editor()->commentField().text();
    rig.reader->onKey(KeyEvent{KeyEvent::Code::Return, ""}, rig.nav);
    CHECK(rig.lib.annotation("EDITME01")->comment == finalComment);
}
