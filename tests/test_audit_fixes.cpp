#include <doctest/doctest.h>

#include <nlohmann/json.hpp>

#include "fake_http.h"
#include "fake_nav.h"
#include "net/errors.h"
#include "plugins/ui_tree.h"
#include "screens/book_notes.h"
#include "screens/goto_page.h"
#include "screens/home.h"
#include "screens/plugin_launcher.h"
#include "screens/remove_account.h"
#include "screens/settings.h"
#include "screens/sync_status.h"
#include "store/db.h"
#include "store/library.h"
#include "sync/webdav.h"
#include "ui/gesture.h"
#include "ui/math.h"
#include "ui/metrics.h"
#include "zotero/api.h"

namespace {

using namespace zk;
using zk::test::FakeHttp;
using zk::test::FakeNav;

Gesture tapAt(Point p) {
    Gesture g;
    g.type = GestureType::Tap;
    g.pos = g.start = p;
    return g;
}

Gesture longPressAt(Point p) {
    Gesture g;
    g.type = GestureType::LongPress;
    g.pos = g.start = p;
    return g;
}

Gesture longPressUpAt(Point p) {
    Gesture g;
    g.type = GestureType::LongPressUp;
    g.pos = g.start = p;
    return g;
}

struct StubAccountsHost final : AccountsHost {
    std::vector<AccountSummary> list;
    std::vector<AccountSummary> accounts(int64_t = 0) override { return list; }
    int64_t wallMs() override { return 0; }
    void switchTo(int64_t) override {}
    void addAccount(Nav&) override {}
    void updateKey(Nav&, int64_t) override {}
    std::unique_ptr<Screen> pinPad(int64_t, PinPadScreen::Purpose, std::function<void(Nav&)>) override { return nullptr; }
    void setLockOnSleep(int64_t, bool) override {}
    bool online() override { return false; }
    uint64_t sendNow() override { return 0; }
    bool sent(uint64_t) override { return false; }
    void remove(Nav&, int64_t) override {}
};

}  // namespace

TEST_CASE("audit: BookNotesScreen LongPressUp does not close the note editor") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "ITEM0001";
    item.title = "Book";
    item.json = "{}";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "ATT00001";
    att.parentKey = item.key;
    att.contentType = "application/epub+zip";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    AnnotationRecord ann;
    ann.key = "ANN00001";
    ann.parentKey = att.key;
    ann.type = "highlight";
    ann.text = "Selected text";
    ann.comment = "Original comment";
    ann.color = "#ffd400";
    ann.pageLabel = "1";
    lib.upsertAnnotation(ann);

    auto row = lib.rowFor(item.key, att.key);
    REQUIRE(row.has_value());
    FakeNav nav(lib);
    BookNotesScreen screen(*row, [](const AnnotationRecord&) {});
    screen.onShow(nav);
    REQUIRE(screen.shown().size() == 1);
    const Point rowPt = screen.rowRects()[0].center();
    screen.onGesture(longPressAt(rowPt), nav);
    CHECK(screen.annotationEditor() != nullptr);
    // Lifting the finger after the long press must keep the editor open.
    screen.onGesture(longPressUpAt(rowPt), nav);
    CHECK(screen.annotationEditor() != nullptr);
}

TEST_CASE("audit: GoToPageScreen fits inside landscape height on 6-inch Kindle") {
    struct MetricsGuard {
        Metrics saved = metrics();
        ~MetricsGuard() { setMetrics(saved); }
    } guard;
    Metrics m = metrics();
    m.width = 1448;
    m.height = 1072;
    setMetrics(m);  // KT4/PW landscape
    const Rect go = GoToPageScreen::keyRect("Go");
    CHECK(go.y >= 0);
    CHECK(go.y + go.h <= metrics().height);
}

TEST_CASE("audit: WebDav check rejects 3xx redirects") {
    FakeHttp http;
    http.expect("PROPFIND", "https://dav.example.org/zotero/", FakeHttp::status(302));
    WebDav dav(http, "https://dav.example.org/zotero/", "alice", "secret");
    UserError err;
    CHECK_FALSE(dav.check(&err));
    CHECK(err.kind != ErrorKind::None);
    CHECK_FALSE(err.message.empty());
}

TEST_CASE("audit: SyncStatus reset, localOnly SyncFinished, and hour/day formatting") {
    SyncStatus st;
    SyncEvent finished;
    finished.kind = SyncEvent::Kind::SyncFinished;
    finished.localOnly = true;
    st.onEvent(finished, 2000);
    // A local-only event must not pretend a network sync just happened.
    CHECK(st.line(2000).empty());

    SyncEvent started;
    started.kind = SyncEvent::Kind::SyncStarted;
    st.onEvent(started, 5000);
    CHECK(st.syncing());

    finished.localOnly = false;
    st.onEvent(finished, 10'000);
    CHECK(st.line(10'000) == "Synced just now");
    CHECK(st.line(10'000 + 2 * 3600'000LL) == "Synced 2 hrs ago");
    CHECK(st.line(10'000 + 3 * 86'400'000LL) == "Synced 3 days ago");

    st.reset();
    CHECK_FALSE(st.syncing());
    CHECK_FALSE(st.hasError());
    CHECK(st.line(10'000).empty());
}

TEST_CASE("audit: ZoteroApi createItems captures unchanged keys") {
    FakeHttp http;
    http.expect("POST", "https://api.zotero.org/users/42/items",
                FakeHttp::ok(R"({"successful":{"0":{"key":"NEW00001","version":5}},"unchanged":{"1":"OLD00002"},"failed":{}})",
                             {{"last-modified-version", "5"}}));
    ZoteroApi api(http, 42, "secret");
    UserError err;
    auto res = api.createItems(nlohmann::json::array({{{"key", "NEW00001"}}, {{"key", "OLD00002"}}}), 4, &err);
    REQUIRE(res.has_value());
    CHECK(res->successful.size() == 1);
    REQUIRE(res->unchangedKeys.count(1) == 1);
    CHECK(res->unchangedKeys.at(1) == "OLD00002");
}

TEST_CASE("audit: hostOf strips credentials and parses bracketed IPv6") {
    CHECK(hostOf("https://user:pass@dav.example.org:8443/zotero/") == "dav.example.org");
    CHECK(hostOf("http://[::1]:8080/dav/") == "[::1]");
}

TEST_CASE("audit: Library::reapplyConflict refuses on read-only group library") {
    Db db = Db::open(":memory:");
    Library lib(db);
    Library::GroupMeta gm;
    gm.id = 999;
    gm.version = 1;
    gm.name = "Read-only Group";
    gm.libraryEditing = "admins";
    gm.fileEditing = "admins";
    gm.admin = false;
    lib.upsertGroup(gm);
    lib.setGroupAccess(999, true, false);

    ItemRecord item;
    item.key = "GRPITEM1";
    item.lib = 999;
    item.title = "Paper";
    item.json = "{}";
    lib.upsertItem(item);

    AttachmentRecord att;
    att.key = "GRPATT01";
    att.parentKey = item.key;
    att.lib = 999;
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);

    AnnotationRecord conflict;
    conflict.key = "CONFL001";
    conflict.parentKey = att.key;
    conflict.lib = 999;
    conflict.type = "highlight";
    conflict.text = "Mine";
    conflict.conflict = true;
    lib.upsertAnnotation(conflict);

    CHECK(lib.reapplyConflict(conflict.key).empty());
    // The conflict record must remain intact (not deleted).
    CHECK(lib.annotation(conflict.key).has_value());
}

TEST_CASE("audit: RemoveAccountScreen locked account hides 0 KB size") {
    StubAccountsHost host;
    AccountSummary acc;
    acc.userId = 22;
    acc.name = "Anna";
    acc.locked = true;
    acc.bytes = 0;
    host.list.push_back(acc);

    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    RemoveAccountScreen screen(host, 22);
    screen.onShow(nav);
    CHECK(screen.removeLabel().find("0 KB") == std::string::npos);
    CHECK(screen.removeLabel().find("Anna") != std::string::npos);
}

TEST_CASE("audit: math scanner handles escaped dollar and unclosed display math") {
    CHECK_FALSE(hasMath(R"(Price is \$5 and \$10)"));
    CHECK_FALSE(hasMath("Unclosed $$x + y"));
}

TEST_CASE("audit: GestureRecognizer recovers on duplicate Down after lost Up") {
    GestureRecognizer gr;
    CHECK(gr.feed({TouchEvent::Type::Down, 0, {100, 100}, 1000}).empty());
    // Finger Up was dropped (e.g. backgrounded); next Down + Up must still yield a Tap.
    CHECK(gr.feed({TouchEvent::Type::Down, 0, {300, 300}, 2000}).empty());
    auto g = gr.feed({TouchEvent::Type::Up, 0, {300, 300}, 2050});
    REQUIRE(g.size() == 1);
    CHECK(g[0].type == GestureType::Tap);
    CHECK(g[0].pos.x == 300);
}

TEST_CASE("audit: parseTree preserves width on Card blocks") {
    std::string why;
    auto tree = parseTree(nlohmann::json{{"kind", "card"}, {"title", "Hi"}, {"width", "40%"}}, &why);
    REQUIRE(tree.has_value());
    CHECK(tree->kind == Block::Kind::Card);
    CHECK(tree->width == Block::Width::Percent);
    CHECK(tree->widthPct == 40);
}

TEST_CASE("audit: SettingsScreen pluginsLine reflects safe mode") {
    PluginsOff off;
    off.reason = "Plugins are off: the app stopped while they were running. Turn on the ones you trust, then restart Zotero.";
    SettingsScreen s(Config{}, nullptr, nullptr, nullptr, nullptr, nullptr, off);
    CHECK(s.pluginsLine() == "Off (safe mode)");
}

TEST_CASE("audit: PluginLauncherScreen exposes Manage button when callback is set") {
    int opened = 0;
    PluginLauncherScreen screen([&](Nav&) { ++opened; });
    CHECK_FALSE(screen.manageRect().empty());
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    screen.onShow(nav);
    screen.onGesture(tapAt(screen.manageRect().center()), nav);
    CHECK(opened == 1);
}

TEST_CASE("audit: HomeScreen collapses empty card void when no readable item exists") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "META0001";
    item.title = "Metadata-only note item";
    item.dateAdded = "2026-01-01T00:00:00Z";
    item.json = "{}";
    lib.upsertItem(item);

    FakeNav nav(lib);
    SyncStatus status;
    HomeActions actions;
    HomeScreen home(status, actions, [] { return int64_t{0}; });
    home.onShow(nav);
    const auto rects = home.recentRowRects();
    REQUIRE(rects.size() == 1);
    // Without a card, RECENT rows start near kCardY (292 + 68 = 360), not below a 400 px void (772+).
    CHECK(rects[0].y < 420);
}
