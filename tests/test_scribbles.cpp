#include <doctest/doctest.h>

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>

#include "app/settings_store.h"
#include "docs/engine_factory.h"
#include "docs/scribble_pdf.h"
#include "fake_engine.h"
#include "fake_http.h"
#include "fake_nav.h"
#include "fn_http.h"
#include "net/write_guard.h"
#include "screens/goto_page.h"
#include "screens/reader.h"
#include "screens/scribble_drawer.h"
#include "store/db.h"
#include "store/library.h"
#include "sync/sync_engine.h"
#include "sync/sync_service.h"
#include "sync/webdav.h"
#include "sync/zotero_storage.h"
#include "ui/canvas.h"
#include "ui/metrics.h"
#include "zotero/api.h"

namespace fs = std::filesystem;
using namespace zk;
using namespace zk::test;
using nlohmann::json;

namespace {

struct TempDir {
    fs::path path;
    TempDir(const std::string& tag) {
        static int seq = 0;
        path = fs::temp_directory_path() / ("zk-scribble-test-" + tag + "-" + std::to_string(++seq));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

PenEvent penEv(PenEvent::Type t, Point p, bool eraser = false) {
    PenEvent e;
    e.type = t;
    e.pos = p;
    e.eraser = eraser;
    return e;
}

bool blockedByGuard(const HttpResponse& r) {
    return r.status == 0 && r.curlCode == -1 && r.curlError.rfind("blocked by write guard: ", 0) == 0;
}

HttpResponse jsonResp(int status, std::string body) {
    HttpResponse r;
    r.status = status;
    r.body = std::move(body);
    return r;
}

HttpRequest makeReq(std::string method, std::string url, std::string body = {}) {
    HttpRequest r;
    r.method = std::move(method);
    r.url = std::move(url);
    r.body = std::move(body);
    return r;
}

}  // namespace

TEST_CASE("scribble_pdf: vector PDF encode/decode lossless round-trip and MuPDF readable") {
    ScribbleDoc doc;
    ScribblePage p1;
    p1.id = "p1";
    p1.grid = ScribbleGrid::Dots;
    p1.strokes.push_back(ScribbleStroke{ScribbleTool::Highlighter, "#ffd400", 20.0f, {{0.10f, 0.25f}, {0.60f, 0.25f}}});
    p1.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.15f, 0.20f}, {0.25f, 0.35f}, {0.40f, 0.22f}}});
    p1.strokes.push_back(ScribbleStroke{ScribbleTool::Marker, "#2ea8e5", 7.0f, {{0.50f, 0.60f}, {0.80f, 0.70f}}});
    doc.pages.push_back(p1);

    ScribblePage p2;
    p2.id = "p2";
    p2.grid = ScribbleGrid::Ruled;
    p2.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#ff6666", 4.0f, {{0.20f, 0.50f}, {0.80f, 0.50f}}});
    doc.pages.push_back(p2);

    const std::string pdf = encodeScribblePdf(doc);
    REQUIRE(pdf.rfind("%PDF-1.4", 0) == 0);
    REQUIRE(pdf.find("%%EOF") != std::string::npos);
    CHECK(pdf.size() < 8192);  // pure vector PDF with zero embedded fonts stays tiny

    const auto decoded = decodeScribblePdf(pdf);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->pages.size() == 2);
    CHECK(decoded->pages[0].grid == ScribbleGrid::Dots);
    CHECK(decoded->pages[1].grid == ScribbleGrid::Ruled);
    REQUIRE(decoded->pages[0].strokes.size() == 3);
    CHECK(decoded->pages[0].strokes[0].tool == ScribbleTool::Highlighter);
    CHECK(decoded->pages[0].strokes[0].color == "#ffd400");
    CHECK(decoded->pages[0].strokes[1].tool == ScribbleTool::Pen);
    CHECK(decoded->pages[0].strokes[2].tool == ScribbleTool::Marker);
    CHECK(decoded->pages[0].strokes[2].color == "#2ea8e5");
    CHECK(decoded->pages[1].strokes.size() == 1);
    CHECK(decoded->pages[1].strokes[0].pts.size() == 2);

    // Verify MuPDF opens and renders our hand-rolled PDF cleanly!
    TempDir tmp("mupdf");
    const fs::path pdfPath = tmp.path / "Scribbles.pdf";
    {
        std::ofstream out(pdfPath, std::ios::binary);
        out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
    }
    UserError err;
    EngineEnv env{"", {}, tmp.path.string()};
    if (auto eng = loadEngine(DocType::Pdf, env, &err)) {
        REQUIRE(eng->open(pdfPath.string(), &err));
        CHECK(eng->pageCount() == 2);
        Layout l;
        l.width = 600;
        l.height = 800;
        eng->setLayout(l);
        PageImage img = eng->render(0);
        CHECK(img.width > 0);
        CHECK(img.height > 0);
    }
}

TEST_CASE("scribble_pdf: sticky-note pseudolink formatting, parsing, and page-number rewrites") {
    const std::string c = scribblePinComment("SCRIB001", 4);
    const auto ref = parseScribblePinComment(c);
    REQUIRE(ref.has_value());
    CHECK(ref->attachmentKey == "SCRIB001");
    CHECK(ref->page == 4);

    // User notes below the pseudolink are preserved when renumbering after deleting an earlier page.
    const std::string withNote = c + "\nLemma 2 proof sketch";
    const std::string updated = updateScribblePinComment(withNote, 3);
    const auto ref2 = parseScribblePinComment(updated);
    REQUIRE(ref2.has_value());
    CHECK(ref2->attachmentKey == "SCRIB001");
    CHECK(ref2->page == 3);
    CHECK(updated.find("Scribble p. 3") != std::string::npos);
    CHECK(updated.find("Lemma 2 proof sketch") != std::string::npos);

    // Ordinary sticky notes are not treated as scribble pins.
    CHECK_FALSE(parseScribblePinComment("Check equation (3.4) against the appendix.").has_value());
}

TEST_CASE("library: Scribbles.pdf is excluded from paper opener and tracked offline") {
    Db db = Db::open(":memory:");
    Library lib(db);

    ItemRecord item;
    item.key = "PAPER001";
    item.itemType = "journalArticle";
    item.title = "Stochastic Calculus";
    lib.upsertItem(item);

    AttachmentRecord paper;
    paper.key = "PDF00001";
    paper.parentKey = "PAPER001";
    paper.filename = "paper.pdf";
    paper.contentType = "application/pdf";
    paper.linkMode = "imported_file";
    lib.upsertAttachment(paper);

    AttachmentRecord scr;
    scr.key = "SCRIB001";
    scr.parentKey = "PAPER001";
    scr.title = "Scribbles";
    scr.filename = "Scribbles.pdf";
    scr.contentType = "application/pdf";
    scr.linkMode = "imported_file";
    lib.upsertAttachment(scr);

    const auto readable = lib.readableAttachments("PAPER001");
    REQUIRE(readable.size() == 1);
    CHECK(readable[0].key == "PDF00001");
    const auto foundScr = lib.scribbleAttachmentFor("PAPER001");
    REQUIRE(foundScr.has_value());
    CHECK(foundScr->key == "SCRIB001");

    // Offline creation on a paper with no Scribbles.pdf yet allocates a valid 8-char key.
    ItemRecord item2;
    item2.key = "PAPER002";
    item2.itemType = "journalArticle";
    item2.title = "Optimal Control";
    lib.upsertItem(item2);

    const std::string key = lib.ensureScribbleAttachmentKey("PAPER002", kMyLibrary);
    CHECK(key.size() == 8);
    CHECK(lib.libraryOf(key) == std::optional<int64_t>{kMyLibrary});

    ScribbleDoc doc;
    doc.pages.push_back(ScribblePage{});
    lib.saveScribbleDoc("PAPER002", key, kMyLibrary, serializeScribbleDoc(doc), true, 123456);
    REQUIRE(lib.dirtyScribbles(kMyLibrary).size() == 1);
    CHECK(lib.dirtyScribbles(kMyLibrary)[0].attachmentKey == key);
    CHECK(lib.dirtyScribbles(kMyLibrary)[0].createdHere);

    lib.markScribbleSynced("PAPER002", key, "deadbeef0123456789abcdef01234567", 123456, 7, "/tmp/Scribbles.pdf");
    CHECK(lib.dirtyScribbles(kMyLibrary).empty());
    CHECK(lib.objectVersion(key) == 7);
    const auto syncedAtt = lib.scribbleAttachmentFor("PAPER002");
    REQUIRE(syncedAtt.has_value());
    CHECK(syncedAtt->key == key);
}

TEST_CASE("scribble drawer: lean toolbox, drawing, eraser, pages, and delete-with-pins prompt") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);

    ScribbleDoc doc;
    doc.pages.push_back(ScribblePage{"p1", ScribbleGrid::Dots, {}});
    doc.pages.push_back(ScribblePage{"p2", ScribbleGrid::Dots, {}});
    doc.pages.push_back(ScribblePage{"p3", ScribbleGrid::Dots, {}});

    int saves = 0;
    int deletedPage = 0;
    bool deletedAdjust = false;
    ScribbleDrawer::Callbacks cb;
    cb.save = [&](const ScribbleDoc&, bool) { ++saves; };
    cb.countPinRefs = [](int p) -> std::pair<int, int> {
        return p == 2 ? std::pair{1, 2} : std::pair{0, 0};
    };
    cb.onPageDeleted = [&](int p, bool adjust) {
        deletedPage = p;
        deletedAdjust = adjust;
    };

    ScribbleDrawer drawer(doc, std::move(cb), true);
    CHECK(drawer.barRect().h == 76);
    CHECK(drawer.pageCount() == 3);
    CHECK(drawer.currentPage1Based() == 1);
    CHECK(drawer.wantsSystemInk());

    // Pen stroke on canvas (save is debounced so pen lift never stalls).
    const Rect cv = drawer.canvasRect();
    const Point a{cv.x + 120, cv.y + 120}, b{cv.x + 360, cv.y + 200};
    CHECK(drawer.onPen(penEv(PenEvent::Type::Down, a), nav));
    CHECK(drawer.onPen(penEv(PenEvent::Type::Move, b), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, b), nav);
    CHECK(drawer.doc().pages[0].strokes.size() == 1);
    CHECK(drawer.canUndo());
    CHECK(saves == 0);
    nav.now += ScribbleDrawer::kSaveDebounceMs;
    drawer.onTick(nav);
    CHECK(saves == 1);

    // Physical flip-eraser removes the stroke.
    CHECK(drawer.onPen(penEv(PenEvent::Type::Down, a, true), nav));
    CHECK(drawer.onPen(penEv(PenEvent::Type::Move, b, true), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, b, true), nav);
    CHECK(drawer.doc().pages[0].strokes.empty());

    // Finger drawing works on canvas (dragsAtOnceFrom = true inside canvas).
    CHECK(drawer.dragsAtOnceFrom(a));
    CHECK_FALSE(drawer.dragsAtOnceFrom(drawer.barRect().center()));
    drawer.onGesture(Gesture{GestureType::DragStart, a, a}, nav);
    drawer.onGesture(Gesture{GestureType::DragMove, a, b}, nav);
    drawer.onGesture(Gesture{GestureType::DragEnd, a, b}, nav);
    CHECK(drawer.doc().pages[0].strokes.size() == 1);

    // Undo removes the stroke.
    drawer.onGesture(tapAt(drawer.undoRect().center()), nav);
    CHECK(drawer.doc().pages[0].strokes.empty());

    // Highlighter disables system WetInk (needs translucent multiply rendering); Marker re-enables it.
    drawer.onGesture(tapAt(drawer.highlighterRect().center()), nav);
    CHECK(drawer.tool() == ScribbleDrawer::Tool::Highlighter);
    CHECK_FALSE(drawer.wantsSystemInk());
    drawer.onGesture(tapAt(drawer.markerRect().center()), nav);
    CHECK(drawer.tool() == ScribbleDrawer::Tool::Marker);
    CHECK(drawer.wantsSystemInk());

    // Expand toggles drawer height.
    const int hCollapsed = drawer.rect().h;
    drawer.onGesture(tapAt(drawer.expandRect().center()), nav);
    CHECK(drawer.expanded());
    CHECK(drawer.rect().h > hCollapsed);

    // Navigate to page 2 (which has pins on & after it) and open overflow -> Delete page.
    drawer.onGesture(tapAt(drawer.nextRect().center()), nav);
    CHECK(drawer.currentPage1Based() == 2);
    drawer.onGesture(tapAt(drawer.moreRect().center()), nav);
    REQUIRE(drawer.hasModal());

    // Render smoke test with overflow menu open.
    Canvas canvas(kScribe.width, kScribe.height);
    drawer.draw(canvas.cr(), true, "Pinned on p. 4");

    // Tap "Delete page…" (last row in overflow menu).
    const Rect mr = drawer.overflowMenuRect();
    drawer.onGesture(tapAt({mr.x + mr.w / 2, mr.y + mr.h - 32}), nav);
    REQUIRE(drawer.deleteModalOpen());
    drawer.draw(canvas.cr(), true, "Pinned on p. 4");

    // Choose button 0 ("Delete & update sticky notes").
    drawer.onGesture(tapAt(drawer.deleteButtonRect(0).center()), nav);
    CHECK_FALSE(drawer.deleteModalOpen());
    CHECK(drawer.pageCount() == 2);
    CHECK(deletedPage == 2);
    CHECK(deletedAdjust);

    // Pin button arms pin placement.
    CHECK(drawer.onGesture(tapAt(drawer.pinRect().center()), nav) == ScribbleDrawer::Result::RequestPin);
    CHECK(drawer.pinArmed());

    // Close button returns Closed.
    CHECK(drawer.onGesture(tapAt(drawer.closeRect().center()), nav) == ScribbleDrawer::Result::Closed);
}

TEST_CASE("reader integration: open scratchpad, pin to PDF page, tap pin to jump, delete page adjusts pins") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    nav.hasSystemInk = true;

    ItemRecord item;
    item.key = "PAPER100";
    item.itemType = "journalArticle";
    item.title = "Ergodic Theory";
    lib.upsertItem(item);

    AttachmentRecord att;
    att.key = "ATT00100";
    att.parentKey = "PAPER100";
    att.filename = "ergodic.pdf";
    att.contentType = "application/pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);

    ItemRow row;
    row.key = "PAPER100";
    row.attachmentKey = "ATT00100";
    row.title = "Ergodic Theory";

    auto reader = std::make_unique<ReaderScreen>(
        row, "/fake/ergodic.pdf", DocType::Pdf,
        [] {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 10;
                return std::unique_ptr<DocumentEngine>(std::move(e));
            });
        },
        6);
    reader->onShow(nav);
    for (int i = 0; i < 40 && !reader->ready(); ++i) {
        reader->onTick(nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(reader->ready());
    CHECK(reader->scribbleControls());

    // Tap Scratch button in footer -> opens drawer and clips WetInk to canvasRect.
    reader->onGesture(tapAt(reader->scratchRect().center()), nav);
    REQUIRE(reader->scribbleOpen());
    CHECK(nav.systemInkRect == reader->scribbleDrawer()->canvasRect());

    // Add a second page and pin page 2 onto the PDF.
    reader->onGesture(tapAt(reader->scribbleDrawer()->addPageRect().center()), nav);
    CHECK(reader->scribbleDrawer()->currentPage1Based() == 2);
    reader->onGesture(tapAt(reader->scribbleDrawer()->pinRect().center()), nav);
    REQUIRE(reader->scribblePinArmed());
    reader->onGesture(tapAt({600, 300}), nav);
    CHECK_FALSE(reader->scribblePinArmed());
    for (int i = 0; i < 40 && lib.annotationsFor("ATT00100").empty(); ++i) {
        reader->onTick(nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto anns = lib.annotationsFor("ATT00100");
    REQUIRE(anns.size() == 1);
    CHECK(anns[0].type == "note");
    const auto ref = parseScribblePinComment(anns[0].comment);
    REQUIRE(ref.has_value());
    CHECK(ref->page == 2);

    // Go back to page 1, close drawer, then tap the sticky-note pin on the PDF -> reopens directly to page 2!
    reader->onGesture(tapAt(reader->scribbleDrawer()->prevRect().center()), nav);
    CHECK(reader->scribbleDrawer()->currentPage1Based() == 1);
    reader->onGesture(tapAt(reader->scribbleDrawer()->closeRect().center()), nav);
    CHECK_FALSE(reader->scribbleOpen());
    CHECK(nav.systemInkRect.empty());

    // Wait for highlights to arrive with the note icon.
    for (int i = 0; i < 40 && reader->highlights().empty(); ++i) {
        reader->onTick(nav);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(reader->highlights().empty());
    const Point pinPos = reader->highlights()[0].rect.center();
    reader->onGesture(tapAt(pinPos), nav);
    REQUIRE(reader->scribbleOpen());
    CHECK(reader->scribbleDrawer()->currentPage1Based() == 2);

    // Now delete page 1 (which precedes our page 2 pin) and choose "Delete & update sticky notes".
    reader->onGesture(tapAt(reader->scribbleDrawer()->prevRect().center()), nav);
    CHECK(reader->scribbleDrawer()->currentPage1Based() == 1);
    reader->onGesture(tapAt(reader->scribbleDrawer()->moreRect().center()), nav);
    const Rect mr = reader->scribbleDrawer()->overflowMenuRect();
    reader->onGesture(tapAt({mr.x + mr.w / 2, mr.y + mr.h - 32}), nav);
    REQUIRE(reader->scribbleDrawer()->deleteModalOpen());
    reader->onGesture(tapAt(reader->scribbleDrawer()->deleteButtonRect(0).center()), nav);

    const auto updatedAnns = lib.annotationsFor("ATT00100");
    REQUIRE(updatedAnns.size() == 1);
    const auto updatedRef = parseScribblePinComment(updatedAnns[0].comment);
    REQUIRE(updatedRef.has_value());
    CHECK(updatedRef->page == 1);  // decremented from 2 -> 1!

    reader->onClose(nav);
}

TEST_CASE("write guard: allows Scribbles.pdf creation and uploads while blocking non-scribble writes") {
    FakeHttp inner;
    std::set<std::string> scribbles{"SCRIB001"};
    WriteGuard guard(inner, [](const std::string&) { return false; });
    guard.setScribbles([&](const std::string& k) { return scribbles.count(k) > 0; }, "https://dav.example.org/dav");

    // 1. Scribbles.pdf attachment creation (version 0) allowed; non-scribble or wrong filename blocked.
    inner.expect("POST", "https://api.zotero.org/users/1/items", jsonResp(200, R"({"successful":{}})"));
    HttpRequest okCreate;
    okCreate.method = "POST";
    okCreate.url = "https://api.zotero.org/users/1/items";
    okCreate.headers = {{"If-Unmodified-Since-Version", "5"}};
    okCreate.body = json::array({{{"key", "SCRIB001"},
                                  {"version", 0},
                                  {"itemType", "attachment"},
                                  {"parentItem", "PAPER001"},
                                  {"linkMode", "imported_file"},
                                  {"title", "Scribbles"},
                                  {"filename", "Scribbles.pdf"},
                                  {"contentType", "application/pdf"},
                                  {"tags", json::array()}}})
                        .dump();
    CHECK(guard.send(okCreate).status == 200);

    // Wrong filename or unknown key or non-zero version -> blocked!
    HttpRequest badFile = okCreate;
    badFile.body = json::array({{{"key", "SCRIB001"},
                                 {"version", 0},
                                 {"itemType", "attachment"},
                                 {"parentItem", "PAPER001"},
                                 {"linkMode", "imported_file"},
                                 {"title", "Scribbles"},
                                 {"filename", "other.pdf"},
                                 {"contentType", "application/pdf"}}})
                       .dump();
    CHECK(blockedByGuard(guard.send(badFile)));

    HttpRequest badKey = okCreate;
    badKey.body = json::array({{{"key", "PAPER999"},
                                {"version", 0},
                                {"itemType", "attachment"},
                                {"parentItem", "PAPER001"},
                                {"linkMode", "imported_file"},
                                {"title", "Scribbles"},
                                {"filename", "Scribbles.pdf"},
                                {"contentType", "application/pdf"}}})
                      .dump();
    CHECK(blockedByGuard(guard.send(badKey)));

    // 2. WebDAV PUT allowed ONLY for <webdavBase>/zotero/<scribbleKey>.(zip|prop).
    inner.expect("PUT", "https://dav.example.org/dav/zotero/SCRIB001.zip", FakeHttp::status(201));
    inner.expect("PUT", "https://dav.example.org/dav/zotero/SCRIB001.prop", FakeHttp::status(201));
    HttpRequest putZip = makeReq("PUT", "https://dav.example.org/dav/zotero/SCRIB001.zip", "PK...");
    HttpRequest putProp = makeReq("PUT", "https://dav.example.org/dav/zotero/SCRIB001.prop", "<properties/>");
    CHECK(guard.send(putZip).status == 201);
    CHECK(guard.send(putProp).status == 201);

    HttpRequest badPut = makeReq("PUT", "https://dav.example.org/dav/zotero/OTHER001.zip", "PK...");
    CHECK(blockedByGuard(guard.send(badPut)));
    HttpRequest badPutExt = makeReq("PUT", "https://dav.example.org/dav/zotero/SCRIB001.pdf", "%PDF");
    CHECK(blockedByGuard(guard.send(badPutExt)));

    // 3. One-shot S3 upload URL: allowed once after allowUploadUrl, blocked on replay or other URL.
    const std::string s3 = "https://zoterofilestorage.s3.amazonaws.com/upload/abc123";
    inner.expect("POST", s3, FakeHttp::status(201));
    HttpRequest s3Post = makeReq("POST", s3, "body");
    CHECK(blockedByGuard(guard.send(s3Post)));  // not authorized yet
    guard.allowUploadUrl(s3);
    CHECK(guard.send(s3Post).status == 201);    // first authorized call passes
    CHECK(blockedByGuard(guard.send(s3Post)));  // replay blocked!
}

TEST_CASE("sync engine: pushScribbles uploads to WebDAV and Zotero Storage through WriteGuard") {
    TempDir tmp("sync");

    SUBCASE("WebDAV upload creates attachment and PUTs valid .zip + .prop") {
        Db db = Db::open(":memory:");
        Library lib(db);
        lib.setLibraryVersion(kMyLibrary, 10);
        ItemRecord item;
        item.key = "PAPER001";
        item.itemType = "journalArticle";
        item.title = "Measure Theory";
        lib.upsertItem(item);

        const std::string attKey = lib.ensureScribbleAttachmentKey("PAPER001", kMyLibrary);
        ScribbleDoc doc;
        ScribblePage p;
        p.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.7f, 0.8f}}});
        doc.pages.push_back(p);
        lib.saveScribbleDoc("PAPER001", attKey, kMyLibrary, serializeScribbleDoc(doc), true, 1700000000000LL);

        FakeHttp inner;
        WriteGuard guard(inner, [&](const std::string& k) { return lib.annotation(k).has_value(); });
        guard.setLibraries([&](const std::string& k) { return lib.libraryOf(k); },
                           [&](int64_t g) { return lib.libraryEditable(g); });
        guard.setScribbles([&](const std::string& k) { return lib.scribbleByAttachmentKey(k).has_value(); },
                           "https://dav.example.org/remote");

        ZoteroApi api(guard, 42, "secret");
        WebDav dav(guard, "https://dav.example.org/remote", "u", "p");
        SyncEngine engine(api, lib);
        engine.setFileStore(&dav, tmp.path.string());

        CHECK(engine.pendingChanges() == 1);

        HttpResponse createResp = jsonResp(200, json{{"successful", {{"0", {{"key", attKey}}}}},
                                                           {"success", {{"0", attKey}}},
                                                           {"unchanged", json::object()},
                                                           {"failed", json::object()}}
                                                          .dump());
        createResp.headers["last-modified-version"] = "11";
        HttpResponse patchResp = FakeHttp::status(204);
        patchResp.headers["last-modified-version"] = "12";
        inner.expect("POST", "https://api.zotero.org/users/42/items", createResp);
        inner.expect("PUT", "https://dav.example.org/remote/zotero/" + attKey + ".zip", FakeHttp::status(201));
        inner.expect("PUT", "https://dav.example.org/remote/zotero/" + attKey + ".prop", FakeHttp::status(201));
        inner.expect("PATCH", "https://api.zotero.org/users/42/items/" + attKey, patchResp);

        SyncReport rep = engine.push();
        REQUIRE_FALSE(rep.error.has_value());
        CHECK(lib.dirtyScribbles(kMyLibrary).empty());
        CHECK(engine.pendingChanges() == 0);
        CHECK(lib.objectVersion(attKey) == 12);
        REQUIRE(inner.sent.size() == 4);
        CHECK(inner.sent[1].method == "PUT");
        CHECK(inner.sent[2].method == "PUT");
        CHECK(inner.sent[2].body.find("<hash>") != std::string::npos);
        CHECK(inner.sent[3].method == "PATCH");
        const json patchBody = json::parse(inner.sent[3].body);
        CHECK(patchBody.size() == 2);
        CHECK(patchBody["md5"].is_string());
        CHECK(patchBody["md5"].get<std::string>().size() == 32);
        CHECK(patchBody["mtime"] == 1700000000000LL);

        // Verify the uploaded ZIP actually contains a valid lossless Scribbles.pdf!
        mz_zip_archive z{};
        REQUIRE(mz_zip_reader_init_mem(&z, inner.sent[1].body.data(), inner.sent[1].body.size(), 0));
        size_t sz = 0;
        void* extracted = mz_zip_reader_extract_file_to_heap(&z, "Scribbles.pdf", &sz, 0);
        REQUIRE(extracted != nullptr);
        std::string extractedPdf(static_cast<const char*>(extracted), sz);
        mz_free(extracted);
        mz_zip_reader_end(&z);
        const auto decoded = decodeScribblePdf(extractedPdf);
        REQUIRE(decoded.has_value());
        CHECK(decoded->pages.size() == 1);
        CHECK(decoded->pages[0].strokes.size() == 1);
    }

    SUBCASE("Zotero Storage 3-step upload passes through WriteGuard") {
        Db db = Db::open(":memory:");
        Library lib(db);
        lib.setLibraryVersion(kMyLibrary, 20);
        ItemRecord item;
        item.key = "PAPER002";
        item.itemType = "journalArticle";
        item.title = "Functional Analysis";
        lib.upsertItem(item);

        const std::string attKey = lib.ensureScribbleAttachmentKey("PAPER002", kMyLibrary);
        ScribbleDoc doc;
        doc.pages.push_back(ScribblePage{});
        lib.saveScribbleDoc("PAPER002", attKey, kMyLibrary, serializeScribbleDoc(doc), true, 1700000001000LL);

        FakeHttp inner;
        WriteGuard guard(inner, [&](const std::string& k) { return lib.annotation(k).has_value(); });
        guard.setLibraries([&](const std::string& k) { return lib.libraryOf(k); },
                           [&](int64_t g) { return lib.libraryEditable(g); });
        guard.setScribbles([&](const std::string& k) { return lib.scribbleByAttachmentKey(k).has_value(); });

        ZoteroApi api(guard, 42, "secret");
        ZoteroStorage storage(guard, 42, "secret");
        storage.setOnAuthorizeUploadUrl([&](const std::string& url) { guard.allowUploadUrl(url); });
        SyncEngine engine(api, lib);
        engine.setFileStore(&storage, tmp.path.string());

        HttpResponse createResp = jsonResp(200, json{{"successful", {{"0", {{"key", attKey}}}}},
                                                           {"success", {{"0", attKey}}},
                                                           {"unchanged", json::object()},
                                                           {"failed", json::object()}}
                                                          .dump());
        createResp.headers["last-modified-version"] = "21";
        const std::string fileEndpoint = "https://api.zotero.org/users/42/items/" + attKey + "/file";
        const std::string s3Url = "https://zoterofilestorage.s3.amazonaws.com/upload/signed123";

        inner.expect("POST", "https://api.zotero.org/users/42/items", createResp);
        inner.expect("POST", fileEndpoint,
                     jsonResp(200, json{{"url", s3Url},
                                              {"contentType", "multipart/form-data; boundary=XYZ"},
                                              {"prefix", "--XYZ\r\n"},
                                              {"suffix", "\r\n--XYZ--\r\n"},
                                              {"uploadKey", "UPLKEY99"}}
                                             .dump()));
        inner.expect("POST", s3Url, FakeHttp::status(201));
        inner.expect("POST", fileEndpoint, FakeHttp::status(204));

        SyncReport rep = engine.push();
        REQUIRE_FALSE(rep.error.has_value());
        CHECK(lib.dirtyScribbles(kMyLibrary).empty());
        REQUIRE(inner.sent.size() == 4);
        CHECK(inner.sent[2].url == s3Url);
        CHECK(inner.sent[2].body.find("%PDF-1.4") != std::string::npos);
        CHECK(inner.sent[3].body == "upload=UPLKEY99");
    }
}

TEST_CASE("standalone PDF scribbles: top-level dc:relation push, WriteGuard, library hiding, and pull discovery") {
    TempDir tmp("standalone");

    SUBCASE("WriteGuard allows valid top-level Scribbles.pdf and blocks invalid standalone/relation shapes") {
        FakeHttp inner;
        std::set<std::string> scribbles{"SCRIB101"};
        std::set<std::string> standalones{"LONEPDF1"};
        std::map<std::string, int64_t> libs{{"SCRIB101", kMyLibrary}, {"LONEPDF1", kMyLibrary}, {"BOOK0001", kMyLibrary},
                                            {"GRPPDF01", 555}, {"GRPSCR01", 555}};
        scribbles.insert("GRPSCR01");
        standalones.insert("GRPPDF01");

        WriteGuard guard(inner, [](const std::string&) { return false; });
        guard.setLibraries(
            [&](const std::string& k) -> std::optional<int64_t> {
                auto it = libs.find(k);
                return it == libs.end() ? std::nullopt : std::optional<int64_t>{it->second};
            },
            [](int64_t g) { return g == 555; });
        guard.setScribbles([&](const std::string& k) { return scribbles.count(k) > 0; }, "",
                           [&](const std::string& k) { return standalones.count(k) > 0; });

        auto postItems = [&](const std::string& url, const json& obj) {
            HttpRequest r = makeReq("POST", url, json::array({obj}).dump());
            r.headers = {{"If-Unmodified-Since-Version", "5"}};
            return guard.send(r);
        };

        // Valid top-level Scribbles.pdf for standalone PDF in My Library -> allowed.
        const json okTop = {{"key", "SCRIB101"},
                            {"version", 0},
                            {"itemType", "attachment"},
                            {"linkMode", "imported_file"},
                            {"title", "Scribbles — Standalone Notes"},
                            {"filename", "Scribbles.pdf"},
                            {"contentType", "application/pdf"},
                            {"tags", json::array({{{"tag", "zk-scribbles"}}})},
                            {"relations", {{"dc:relation", "http://zotero.org/users/42/items/LONEPDF1"}}}};
        inner.expect("POST", "https://api.zotero.org/users/42/items", jsonResp(200, R"({"successful":{}})"));
        CHECK(postItems("https://api.zotero.org/users/42/items", okTop).status == 200);

        // Valid top-level Scribbles.pdf in a writable group -> allowed.
        const json okGrp = {{"key", "GRPSCR01"},
                            {"version", 0},
                            {"itemType", "attachment"},
                            {"linkMode", "imported_file"},
                            {"title", "Scribbles — Group PDF"},
                            {"filename", "Scribbles.pdf"},
                            {"contentType", "application/pdf"},
                            {"tags", json::array({{{"tag", "zk-scribbles"}}})},
                            {"relations", {{"dc:relation", "http://zotero.org/groups/555/items/GRPPDF01"}}}};
        inner.expect("POST", "https://api.zotero.org/groups/555/items", jsonResp(200, R"({"successful":{}})"));
        CHECK(postItems("https://api.zotero.org/groups/555/items", okGrp).status == 200);

        // Child attachment under a standalone PDF -> blocked (Zotero would reject attachment-under-attachment).
        const json badChildOfStandalone = {{"key", "SCRIB101"},
                                           {"version", 0},
                                           {"itemType", "attachment"},
                                           {"parentItem", "LONEPDF1"},
                                           {"linkMode", "imported_file"},
                                           {"title", "Scribbles"},
                                           {"filename", "Scribbles.pdf"},
                                           {"contentType", "application/pdf"}};
        CHECK(blockedByGuard(postItems("https://api.zotero.org/users/42/items", badChildOfStandalone)));

        // Missing zk-scribbles tag -> blocked.
        json noTag = okTop;
        noTag["tags"] = json::array();
        CHECK(blockedByGuard(postItems("https://api.zotero.org/users/42/items", noTag)));

        // Relation targeting a non-standalone regular item -> blocked.
        json relBook = okTop;
        relBook["relations"]["dc:relation"] = "http://zotero.org/users/42/items/BOOK0001";
        CHECK(blockedByGuard(postItems("https://api.zotero.org/users/42/items", relBook)));

        // Relation targeting a different userId -> blocked.
        json wrongUser = okTop;
        wrongUser["relations"]["dc:relation"] = "http://zotero.org/users/99/items/LONEPDF1";
        CHECK(blockedByGuard(postItems("https://api.zotero.org/users/42/items", wrongUser)));

        // Relation targeting a group item from My Library -> blocked.
        json crossLib = okTop;
        crossLib["relations"]["dc:relation"] = "http://zotero.org/groups/555/items/GRPPDF01";
        CHECK(blockedByGuard(postItems("https://api.zotero.org/users/42/items", crossLib)));
    }

    SUBCASE("pushScribbles sends top-level payload with dc:relation and keeps Scribbles.pdf out of items") {
        Db db = Db::open(":memory:");
        Library lib(db);
        lib.setLibraryVersion(kMyLibrary, 10);

        // Standalone PDF: top-level attachment + corresponding items row with itemType == "attachment".
        ItemRecord loneItem;
        loneItem.key = "LONEPDF1";
        loneItem.itemType = "attachment";
        loneItem.title = "Lecture Notes on PDEs";
        lib.upsertItem(loneItem);

        AttachmentRecord loneAtt;
        loneAtt.key = "LONEPDF1";
        loneAtt.parentKey = "";
        loneAtt.title = "Lecture Notes on PDEs";
        loneAtt.filename = "pde_notes.pdf";
        loneAtt.contentType = "application/pdf";
        loneAtt.linkMode = "imported_file";
        lib.upsertAttachment(loneAtt);

        REQUIRE(lib.isStandaloneAttachment("LONEPDF1"));

        const std::string scrKey = lib.ensureScribbleAttachmentKey("LONEPDF1", kMyLibrary);
        ScribbleDoc doc;
        doc.pages.push_back(ScribblePage{});
        lib.saveScribbleDoc("LONEPDF1", scrKey, kMyLibrary, serializeScribbleDoc(doc), true, 1700000002000LL);

        FakeHttp inner;
        WriteGuard guard(inner, [&](const std::string& k) { return lib.annotation(k).has_value(); });
        guard.setLibraries([&](const std::string& k) { return lib.libraryOf(k); },
                           [&](int64_t g) { return lib.libraryEditable(g); });
        guard.setScribbles([&](const std::string& k) { return lib.scribbleByAttachmentKey(k).has_value(); },
                           "https://dav.example.org/dav",
                           [&](const std::string& k) { return lib.isStandaloneAttachment(k); });

        ZoteroApi api(guard, 42, "secret");
        WebDav dav(guard, "https://dav.example.org/dav", "u", "p");
        SyncEngine engine(api, lib);
        engine.setFileStore(&dav, tmp.path.string());

        HttpResponse createResp = jsonResp(200, json{{"successful", {{"0", {{"key", scrKey}}}}},
                                                     {"success", {{"0", scrKey}}},
                                                     {"unchanged", json::object()},
                                                     {"failed", json::object()}}
                                                    .dump());
        createResp.headers["last-modified-version"] = "11";
        HttpResponse patchResp = FakeHttp::status(204);
        patchResp.headers["last-modified-version"] = "12";
        inner.expect("POST", "https://api.zotero.org/users/42/items", createResp);
        inner.expect("PUT", "https://dav.example.org/dav/zotero/" + scrKey + ".zip", FakeHttp::status(201));
        inner.expect("PUT", "https://dav.example.org/dav/zotero/" + scrKey + ".prop", FakeHttp::status(201));
        inner.expect("PATCH", "https://api.zotero.org/users/42/items/" + scrKey, patchResp);

        SyncReport rep = engine.push();
        REQUIRE_FALSE(rep.error.has_value());
        REQUIRE(inner.sent.size() == 4);
        CHECK(inner.sent[3].method == "PATCH");
        CHECK(lib.objectVersion(scrKey) == 12);

        // Verify POST /items payload shape.
        const json body = json::parse(inner.sent[0].body);
        REQUIRE(body.is_array());
        REQUIRE(body.size() == 1);
        const json& sentObj = body[0];
        CHECK_FALSE(sentObj.contains("parentItem"));
        CHECK(sentObj["itemType"] == "attachment");
        CHECK(sentObj["linkMode"] == "imported_file");
        CHECK(sentObj["filename"] == "Scribbles.pdf");
        CHECK(sentObj["contentType"] == "application/pdf");
        CHECK(sentObj["title"] == "Scribbles \xe2\x80\x94 Lecture Notes on PDEs");
        CHECK(sentObj["tags"] == json::array({{{"tag", "zk-scribbles"}}}));
        CHECK(sentObj["relations"] == json{{"dc:relation", "http://zotero.org/users/42/items/LONEPDF1"}});

        // Verify local DB state: hidden from library items, discoverable via scribbleAttachmentFor.
        CHECK_FALSE(lib.item(scrKey).has_value());
        const auto rows = lib.rows(ListQuery{});
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].key == "LONEPDF1");

        const auto found = lib.scribbleAttachmentFor("LONEPDF1");
        REQUIRE(found.has_value());
        CHECK(found->key == scrKey);
        CHECK(found->parentKey.empty());
        CHECK(found->relationKey == "LONEPDF1");
    }

    SUBCASE("pull hides top-level Scribbles.pdf from library list and discovers it via dc:relation") {
        Db db = Db::open(":memory:");
        Library lib(db);

        FakeHttp inner;
        ZoteroApi api(inner, 42, "secret");
        SyncEngine engine(api, lib);

        HttpResponse emptyCol = jsonResp(200, "{}");
        emptyCol.headers["last-modified-version"] = "15";
        inner.expect("GET", "https://api.zotero.org/users/42/collections?since=0&format=versions", emptyCol);

        HttpResponse itemVers = jsonResp(200, json{{"LONEPDF2", 12}, {"SCRIB009", 15}}.dump());
        itemVers.headers["last-modified-version"] = "15";
        inner.expect("GET", "https://api.zotero.org/users/42/items?since=0&format=versions&includeTrashed=1&itemType=-annotation", itemVers);

        const json fetched = json::array({
            {{"key", "LONEPDF2"},
             {"version", 12},
             {"data",
              {{"key", "LONEPDF2"},
               {"version", 12},
               {"itemType", "attachment"},
               {"linkMode", "imported_file"},
               {"title", "Probability Theory"},
               {"filename", "prob.pdf"},
               {"contentType", "application/pdf"},
               {"md5", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}}}},
            {{"key", "SCRIB009"},
             {"version", 15},
             {"data",
              {{"key", "SCRIB009"},
               {"version", 15},
               {"itemType", "attachment"},
               {"linkMode", "imported_file"},
               {"title", "Scribbles \xe2\x80\x94 Probability Theory"},
               {"filename", "Scribbles.pdf"},
               {"contentType", "application/pdf"},
               {"md5", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
               {"tags", json::array({{{"tag", "zk-scribbles"}}})},
               {"relations", {{"dc:relation", json::array({"http://zotero.org/users/42/items/LONEPDF2"})}}}}}}
        });
        HttpResponse itemsResp = jsonResp(200, fetched.dump());
        itemsResp.headers["last-modified-version"] = "15";
        inner.expect("GET", "https://api.zotero.org/users/42/items?itemKey=LONEPDF2,SCRIB009&format=json&includeTrashed=1", itemsResp);

        HttpResponse delResp = jsonResp(200, R"({"collections":[],"items":[],"settings":[]})");
        delResp.headers["last-modified-version"] = "15";
        inner.expect("GET", "https://api.zotero.org/users/42/deleted?since=0", delResp);

        HttpResponse settingsResp = jsonResp(200, "{}");
        settingsResp.headers["last-modified-version"] = "15";
        inner.expect("GET", "https://api.zotero.org/users/42/settings?since=0", settingsResp);

        SyncReport rep = engine.pull(nullptr);
        REQUIRE_FALSE(rep.error.has_value());

        // Only the standalone PDF appears in the Kindle library list; Scribbles.pdf is hidden!
        const auto rows = lib.rows(ListQuery{});
        REQUIRE(rows.size() == 1);
        CHECK(rows[0].key == "LONEPDF2");
        CHECK_FALSE(lib.item("SCRIB009").has_value());

        // Scribbles.pdf is stored in attachments and discovered for LONEPDF2 via dc:relation!
        const auto scr = lib.scribbleAttachmentFor("LONEPDF2");
        REQUIRE(scr.has_value());
        CHECK(scr->key == "SCRIB009");
        CHECK(scr->parentKey.empty());
        CHECK(scr->relationKey == "LONEPDF2");
        CHECK(scr->md5 == "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    }
}

TEST_CASE("library migration: schema 12 database upgrades in place to 13 without losing data") {
    Db db = Db::open(":memory:");
    // Build a realistic schema-12 database (no scribble_docs table, no attachments.relationKey column).
    db.exec(R"sql(
        CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);
        CREATE TABLE items (
          id INTEGER PRIMARY KEY, key TEXT NOT NULL UNIQUE, version INTEGER NOT NULL DEFAULT 0,
          itemType TEXT NOT NULL DEFAULT '', title TEXT NOT NULL DEFAULT '', date TEXT NOT NULL DEFAULT '',
          publication TEXT NOT NULL DEFAULT '', parentKey TEXT NOT NULL DEFAULT '',
          creators TEXT NOT NULL DEFAULT '[]', collections TEXT NOT NULL DEFAULT '[]',
          tags TEXT NOT NULL DEFAULT '[]', dateAdded TEXT NOT NULL DEFAULT '',
          dateModified TEXT NOT NULL DEFAULT '', json TEXT NOT NULL DEFAULT '{}',
          creatorsText TEXT NOT NULL DEFAULT '', tagsText TEXT NOT NULL DEFAULT '',
          year TEXT NOT NULL DEFAULT '', sortCreator TEXT NOT NULL DEFAULT '',
          readableKey TEXT NOT NULL DEFAULT '', readableType TEXT NOT NULL DEFAULT '',
          titleKey TEXT NOT NULL DEFAULT '', authorKey TEXT NOT NULL DEFAULT '',
          lib INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE reading_state (itemKey TEXT PRIMARY KEY, attachmentKey TEXT NOT NULL DEFAULT '',
          openedMs INTEGER NOT NULL DEFAULT 0, progress REAL NOT NULL DEFAULT 0, location TEXT NOT NULL DEFAULT '');
        CREATE TABLE file_reading (attachmentKey TEXT PRIMARY KEY, location TEXT NOT NULL DEFAULT '',
          progress REAL NOT NULL DEFAULT 0);
        CREATE TABLE item_collections (itemKey TEXT NOT NULL, collectionKey TEXT NOT NULL,
          PRIMARY KEY (collectionKey, itemKey));
        CREATE TABLE collections (key TEXT PRIMARY KEY, name TEXT NOT NULL DEFAULT '',
          parentKey TEXT NOT NULL DEFAULT '', version INTEGER NOT NULL DEFAULT 0, lib INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE attachments (
          key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', contentType TEXT NOT NULL DEFAULT '',
          filename TEXT NOT NULL DEFAULT '', md5 TEXT NOT NULL DEFAULT '', linkMode TEXT NOT NULL DEFAULT '',
          mtime INTEGER NOT NULL DEFAULT 0, localPath TEXT NOT NULL DEFAULT '', state INTEGER NOT NULL DEFAULT 0,
          title TEXT NOT NULL DEFAULT '', lib INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE annotations (
          key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', type TEXT NOT NULL DEFAULT '',
          text TEXT NOT NULL DEFAULT '', comment TEXT NOT NULL DEFAULT '', color TEXT NOT NULL DEFAULT '',
          pageLabel TEXT NOT NULL DEFAULT '', sortIndex TEXT NOT NULL DEFAULT '', position TEXT NOT NULL DEFAULT '',
          tags TEXT NOT NULL DEFAULT '[]', version INTEGER NOT NULL DEFAULT 0, dirty INTEGER NOT NULL DEFAULT 0,
          conflict INTEGER NOT NULL DEFAULT 0, createdHere INTEGER NOT NULL DEFAULT 0,
          json TEXT NOT NULL DEFAULT '{}', dateModified TEXT NOT NULL DEFAULT '',
          deletedHere INTEGER NOT NULL DEFAULT 0, localOnly INTEGER NOT NULL DEFAULT 0,
          conflictOf TEXT NOT NULL DEFAULT '', lib INTEGER NOT NULL DEFAULT 0,
          authorId INTEGER NOT NULL DEFAULT 0, authorName TEXT NOT NULL DEFAULT '');
        CREATE TABLE notes (key TEXT PRIMARY KEY, parentKey TEXT NOT NULL DEFAULT '', html TEXT NOT NULL DEFAULT '',
          version INTEGER NOT NULL DEFAULT 0, json TEXT NOT NULL DEFAULT '{}', dateModified TEXT NOT NULL DEFAULT '',
          createdBy TEXT NOT NULL DEFAULT '', lib INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE tracked_attachments (key TEXT PRIMARY KEY);
        CREATE TABLE object_versions (key TEXT PRIMARY KEY, version INTEGER NOT NULL);
        CREATE TABLE reading_positions (attachmentKey TEXT PRIMARY KEY, remote TEXT NOT NULL DEFAULT '',
          remoteVersion INTEGER NOT NULL DEFAULT 0, local TEXT NOT NULL DEFAULT '', dirty INTEGER NOT NULL DEFAULT 0,
          remoteNew INTEGER NOT NULL DEFAULT 0, lastSent TEXT NOT NULL DEFAULT '');
        CREATE TABLE read_marks (itemKey TEXT PRIMARY KEY, read INTEGER NOT NULL, tag TEXT NOT NULL);
        CREATE VIRTUAL TABLE item_fts USING fts5(title, creators, publication, tags,
          tokenize='unicode61 remove_diacritics 2');
        CREATE VIRTUAL TABLE note_fts USING fts5(text, comment, tags, tokenize='unicode61 remove_diacritics 2');
        CREATE TABLE libraries (id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT '',
          groupVersion INTEGER NOT NULL DEFAULT 0, libraryVersion INTEGER NOT NULL DEFAULT 0,
          settingsVersion INTEGER NOT NULL DEFAULT 0, annotationsVersion INTEGER NOT NULL DEFAULT 0,
          notesBackfill INTEGER NOT NULL DEFAULT 0, attachmentTitlesBackfill INTEGER NOT NULL DEFAULT 0,
          owner INTEGER NOT NULL DEFAULT 0, admin INTEGER NOT NULL DEFAULT 0,
          libraryEditing TEXT NOT NULL DEFAULT '', fileEditing TEXT NOT NULL DEFAULT '',
          keyRead INTEGER NOT NULL DEFAULT 1, keyWrite INTEGER NOT NULL DEFAULT 0,
          canEdit INTEGER NOT NULL DEFAULT 0, canEditFiles INTEGER NOT NULL DEFAULT 0,
          enabled INTEGER NOT NULL DEFAULT 1, gone INTEGER NOT NULL DEFAULT 0);
        CREATE TABLE plugin_changes (id TEXT PRIMARY KEY, seq INTEGER NOT NULL, pluginId TEXT NOT NULL,
          kind TEXT NOT NULL, itemKey TEXT NOT NULL DEFAULT '', parentKey TEXT NOT NULL DEFAULT '',
          value TEXT NOT NULL DEFAULT '', dependsOn TEXT NOT NULL DEFAULT '', state TEXT NOT NULL DEFAULT 'pending',
          message TEXT NOT NULL DEFAULT '', createdMs INTEGER NOT NULL DEFAULT 0, sentMs INTEGER NOT NULL DEFAULT 0);

        INSERT INTO items (key, version, itemType, title, readableKey, readableType)
          VALUES ('ITEM1234', 42, 'journalArticle', 'Preserved Paper', 'PDF12345', 'PDF');
        INSERT INTO attachments (key, parentKey, contentType, filename, linkMode, state, localPath)
          VALUES ('PDF12345', 'ITEM1234', 'application/pdf', 'paper.pdf', 'imported_file', 2, '/tmp/paper.pdf');
        INSERT INTO annotations (key, parentKey, type, comment, dirty, createdHere)
          VALUES ('ANNO1234', 'PDF12345', 'note', 'Unsent local note', 1, 1);
        INSERT INTO meta (key, value) VALUES ('libraryVersion', '99');
    )sql");
    db.setUserVersion(12);

    Library lib(db);
    CHECK(db.userVersion() == 15);
    CHECK(lib.libraryVersion() == 99);
    const auto rows = lib.rows(ListQuery{});
    REQUIRE(rows.size() == 1);
    CHECK(rows[0].key == "ITEM1234");
    CHECK(rows[0].title == "Preserved Paper");
    CHECK(rows[0].attachmentKey == "PDF12345");
    const auto anns = lib.annotationsFor("PDF12345");
    REQUIRE(anns.size() == 1);
    CHECK(anns[0].comment == "Unsent local note");
    CHECK(anns[0].dirty);
    // And scribble_docs + attachments.relationKey are ready to use!
    const std::string scrKey = lib.ensureScribbleAttachmentKey("ITEM1234", kMyLibrary);
    CHECK(scrKey.size() == 8);
}

TEST_CASE("scribble drawer: smooth ink avoids full-canvas refresh on lift and defers color/highlighter settle") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    nav.now = 1000;

    ScribbleDoc doc;
    doc.pages.push_back(ScribblePage{"p1", ScribbleGrid::Dots, {}});
    int saves = 0;
    ScribbleDrawer::Callbacks cb;
    cb.save = [&](const ScribbleDoc&, bool) { ++saves; };

    ScribbleDrawer drawer(doc, std::move(cb), true);
    const Rect cv = drawer.canvasRect();
    const Point a{cv.x + 120, cv.y + 120}, b{cv.x + 260, cv.y + 160};

    // 1st black stroke: live ink via Waveform::Ink; lift only lights up undoRect (never canvasRect!).
    nav.damages.clear();
    nav.painted.clear();
    CHECK(drawer.onPen(penEv(PenEvent::Type::Down, a), nav));
    CHECK(drawer.onPen(penEv(PenEvent::Type::Move, b), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, b), nav);
    REQUIRE_FALSE(nav.painted.empty());
    for (const auto& p : nav.painted) CHECK(p.waveform == Waveform::Ink);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].rect == drawer.undoRect());

    // 2nd black stroke: ZERO damage on lift; after 600 ms idle, tight Waveform::Ui (GL16) settle clears A2 artefacts.
    nav.damages.clear();
    CHECK(drawer.onPen(penEv(PenEvent::Type::Down, {a.x, a.y + 80}), nav));
    CHECK(drawer.onPen(penEv(PenEvent::Type::Move, {b.x, b.y + 80}), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, {b.x, b.y + 80}), nav);
    CHECK(nav.damages.empty());
    nav.now += ScribbleDrawer::kColorSettleMs + 50;
    drawer.onTick(nav);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].waveform == Waveform::Ui);
    CHECK(nav.damages[0].rect.w < cv.w / 2);
    CHECK(nav.damages[0].rect.h < cv.h / 2);

    // Highlighter uses Waveform::Highlight (WFM_GL16, never 1-bit WFM_A2) and defers tight Quality settle 600 ms.
    drawer.onGesture(tapAt(drawer.highlighterRect().center()), nav);
    nav.damages.clear();
    nav.painted.clear();
    const Point h0{cv.x + 300, cv.y + 200}, h1{cv.x + 520, cv.y + 220};
    CHECK(drawer.onPen(penEv(PenEvent::Type::Down, h0), nav));
    CHECK(drawer.onPen(penEv(PenEvent::Type::Move, h1), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, h1), nav);
    REQUIRE_FALSE(nav.painted.empty());
    for (const auto& p : nav.painted) CHECK(p.waveform == Waveform::Highlight);
    CHECK(nav.damages.empty());

    // Before 600 ms: no settle yet.
    nav.now += ScribbleDrawer::kColorSettleMs - 50;
    drawer.onTick(nav);
    CHECK(nav.damages.empty());

    // At >= 600 ms idle: settles ONLY the tight bounding box (much smaller than full canvasRect) in Quality.
    nav.now += 60;
    drawer.onTick(nav);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].waveform == Waveform::Quality);
    CHECK(nav.damages[0].rect.w < cv.w / 2);
    CHECK(nav.damages[0].rect.h < cv.h / 2);
    CHECK(nav.damages[0].rect.contains(h0));
    CHECK(nav.damages[0].rect.contains(h1));

    // Disjoint strokes in opposite corners settle as separate small rects, never a full-canvas union.
    drawer.onGesture(tapAt(drawer.penRect().center()), nav);
    nav.damages.clear();
    const Point c0{cv.x + 80, cv.y + 80}, c1{cv.x + 160, cv.y + 110};
    const Point d0{cv.x + cv.w - 180, cv.y + cv.h - 140}, d1{cv.x + cv.w - 80, cv.y + cv.h - 90};
    drawer.onPen(penEv(PenEvent::Type::Down, c0), nav);
    drawer.onPen(penEv(PenEvent::Type::Move, c1), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, c1), nav);
    drawer.onPen(penEv(PenEvent::Type::Down, d0), nav);
    drawer.onPen(penEv(PenEvent::Type::Move, d1), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, d1), nav);
    nav.damages.clear();
    nav.now += ScribbleDrawer::kColorSettleMs + 50;
    drawer.onTick(nav);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].rect.w < cv.w / 2);
    CHECK(nav.damages[0].rect.h < cv.h / 2);
    nav.damages.clear();
    drawer.onTick(nav);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].rect.w < cv.w / 2);
    CHECK(nav.damages[0].rect.h < cv.h / 2);
    nav.damages.clear();
    drawer.onTick(nav);
    CHECK(nav.damages.empty());
}

TEST_CASE("reader integration: right-aligned Scratch pill, scroll PDF under drawer, tap outside closes") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);

    ItemRecord item;
    item.key = "PAPER777";
    item.itemType = "journalArticle";
    item.title = "PDE Notes";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "PDF77777";
    att.parentKey = "PAPER777";
    att.filename = "pde.pdf";
    att.contentType = "application/pdf";
    att.linkMode = "imported_file";
    att.state = AttachmentRecord::State::Local;
    att.localPath = "/tmp/pde.pdf";
    lib.upsertAttachment(att);

    ItemRow row;
    row.key = "PAPER777";
    row.attachmentKey = "PDF77777";
    row.title = item.title;

    auto reader = std::make_unique<ReaderScreen>(
        row, att.localPath, DocType::Pdf,
        [] {
            return std::make_unique<RenderWorker>([](DocType) {
                auto e = std::make_unique<FakeEngine>();
                e->pages = 4;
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

    // Scratch pill is anchored flush-right in the footer (right of colour dots).
    CHECK(reader->scratchRect().x + reader->scratchRect().w == kScribe.width - 60);
    CHECK(reader->scratchRect().x > reader->colourChipRect().x);

    // Open scratchpad and verify PDF above it steps in discrete column-style slices on swipe.
    reader->onGesture(tapAt(reader->scratchRect().center()), nav);
    REQUIRE(reader->scribbleOpen());
    REQUIRE(reader->scribbleSlices() >= 2);
    CHECK(reader->scribbleSlice() == 0);
    CHECK(reader->scribblePanY() == 0);

    // Swipe Up advances through remaining slices and turns to the next PDF page at the end.
    const int totalSlices = reader->scribbleSlices();
    for (int s = 1; s < totalSlices; ++s) {
        reader->onGesture(Gesture{GestureType::Swipe, {500, 300}, {500, 600}, Direction::Up}, nav);
        CHECK(reader->scribbleSlice() == s);
        CHECK(reader->scribblePanY() > 0);
    }
    reader->onGesture(Gesture{GestureType::Swipe, {500, 300}, {500, 600}, Direction::Up}, nav);
    for (int i = 0; i < 40 && reader->page() != 1; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    CHECK(reader->page() == 1);
    CHECK(reader->scribbleSlice() == 0);

    // Swipe Down at the beginning of page 1 returns to page 0 (landing on its bottom slice).
    reader->onGesture(Gesture{GestureType::Swipe, {500, 600}, {500, 300}, Direction::Down}, nav);
    for (int i = 0; i < 40 && reader->page() != 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        reader->onTick(nav);
    }
    CHECK(reader->page() == 0);
    CHECK(reader->scribbleSlice() == reader->scribbleSlices() - 1);

    // Swipes route by g.start (not g.pos): a Swipe Up starting inside the scratchpad that lifts
    // above its top edge scrolls the scratchpad and NEVER turns the PDF paper above it.
    const int drawerTop = reader->scribbleDrawer()->rect().y;
    const int sliceBefore = reader->scribbleSlice();
    const int scrollBefore = reader->scribbleDrawer()->scrollY();
    reader->onGesture(Gesture{GestureType::Swipe, {500, drawerTop - 120}, {500, drawerTop + 260}, Direction::Up}, nav);
    CHECK(reader->scribbleDrawer()->scrollY() > scrollBefore);
    CHECK(reader->page() == 0);
    CHECK(reader->scribbleSlice() == sliceBefore);

    // Conversely, a Swipe Down starting in the PDF strip above that lifts inside the scratchpad
    // scrolls the PDF strip (not the scratchpad).
    const int scrollAfter = reader->scribbleDrawer()->scrollY();
    reader->onGesture(Gesture{GestureType::Swipe, {500, drawerTop + 120}, {500, drawerTop - 180}, Direction::Down}, nav);
    CHECK(reader->scribbleSlice() == sliceBefore - 1);
    CHECK(reader->scribbleDrawer()->scrollY() == scrollAfter);

    // Render smoke test on bottom slice.
    Canvas canvas(kScribe.width, kScribe.height);
    canvas.setPaintRegion({0, 0, kScribe.width, kScribe.height});
    reader->draw(canvas);

    // Tap outside the drawer closes it and resets slice offset.
    reader->onGesture(tapAt({500, 300}), nav);
    CHECK_FALSE(reader->scribbleOpen());
    CHECK(reader->scribbleSlice() == 0);
    CHECK(reader->scribblePanY() == 0);
}

TEST_CASE("scribble drawer: erase damages only erased stroke bounds and pen Kindles ignore finger drawing") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    nav.now = 1000;

    ScribbleDoc doc;
    doc.pages.push_back(ScribblePage{"p1", ScribbleGrid::Dots, {}});
    ScribbleDrawer drawer(doc, {}, true, /*allowFingerDraw=*/false);
    const Rect cv = drawer.canvasRect();
    const Point a{cv.x + 120, cv.y + 120}, b{cv.x + 260, cv.y + 160};

    // Finger drag and tap on canvas draw nothing when allowFingerDraw == false (Scribe / pen Kindle).
    CHECK_FALSE(drawer.dragsAtOnceFrom(a));
    drawer.onGesture(Gesture{GestureType::DragStart, a, a}, nav);
    drawer.onGesture(Gesture{GestureType::DragMove, b, a}, nav);
    drawer.onGesture(Gesture{GestureType::DragEnd, b, a}, nav);
    drawer.onGesture(tapAt(a), nav);
    CHECK(drawer.doc().pages[0].strokes.empty());

    // Draw two strokes with the stylus, then erase one: only the erased stroke's tight bbox is damaged (not barRect/rect!).
    drawer.onPen(penEv(PenEvent::Type::Down, a), nav);
    drawer.onPen(penEv(PenEvent::Type::Move, b), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, b), nav);
    drawer.onPen(penEv(PenEvent::Type::Down, {a.x + 500, a.y + 200}), nav);
    drawer.onPen(penEv(PenEvent::Type::Move, {b.x + 500, b.y + 200}), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, {b.x + 500, b.y + 200}), nav);
    REQUIRE(drawer.doc().pages[0].strokes.size() == 2);

    nav.damages.clear();
    drawer.onPen(penEv(PenEvent::Type::Down, a, /*eraser=*/true), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, a, /*eraser=*/true), nav);
    REQUIRE(drawer.doc().pages[0].strokes.size() == 1);
    REQUIRE(nav.damages.size() == 1);
    CHECK(nav.damages[0].rect.w < cv.w / 2);
    CHECK(nav.damages[0].rect.h < cv.h / 2);
    CHECK(nav.damages[0].rect.y >= cv.y);  // strictly inside canvas, toolbar untouched!
}

TEST_CASE("scribble drawer: deleting the only page clears badge to 0, closes drawer, and trashes synced Scribbles.pdf") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord paper;
    paper.key = "PAPER001";
    paper.itemType = "journalArticle";
    paper.title = "Paper";
    lib.upsertItem(paper);
    AttachmentRecord pdf;
    pdf.key = "PDF00001";
    pdf.parentKey = "PAPER001";
    pdf.contentType = "application/pdf";
    pdf.filename = "paper.pdf";
    pdf.linkMode = "imported_file";
    lib.upsertAttachment(pdf);
    // Simulate a previously synced 1-page Scribbles.pdf attachment (version 12).
    ScribbleDoc initial;
    initial.pages.push_back({"sc-1", ScribbleGrid::Dots, {ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.1f}, {0.3f, 0.3f}}}}});
    lib.saveScribbleDoc("PAPER001", "SCRIB001", kMyLibrary, serializeScribbleDoc(initial), false, 100);
    lib.markScribbleSynced("PAPER001", "SCRIB001", "deadbeef", 100, 12, "", false, "Scribbles");

    FakeNav nav(lib);
    nav.now = 2000;
    auto row = lib.rowFor("PAPER001");
    REQUIRE(row);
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
    CHECK(reader->scribblePageCount() == 1);

    reader->onGesture(tapAt(reader->scratchRect().center()), nav);
    REQUIRE(reader->scribbleOpen());
    auto* drawer = reader->scribbleDrawer();
    REQUIRE(drawer);

    // Open overflow menu (⋯) -> Delete page (row 4) -> confirm Delete page.
    reader->onGesture(tapAt(drawer->moreRect().center()), nav);
    reader->onGesture(tapAt(drawer->overflowRowRect(4).center()), nav);
    REQUIRE(drawer->deleteModalOpen());
    reader->onGesture(tapAt(drawer->deleteButtonRect(0).center()), nav);

    // Drawer closed, badge count back to 0, scribble doc deleted, synced Scribbles.pdf queued for Zotero Trash!
    CHECK_FALSE(reader->scribbleOpen());
    CHECK(reader->scribblePageCount() == 0);
    CHECK_FALSE(lib.scribbleDoc("PAPER001").has_value());
    CHECK_FALSE(lib.attachment("SCRIB001").has_value());
    const auto trashes = lib.pendingAttachmentTrashes();
    REQUIRE(trashes.size() == 1);
    CHECK(trashes[0].key == "SCRIB001");
    CHECK(trashes[0].version == 12);
}

TEST_CASE("attachment trash: WriteGuard enforces queued version and SyncEngine sends PATCH deleted=1") {
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord paper;
    paper.key = "PAPER001";
    paper.itemType = "journalArticle";
    paper.title = "Paper";
    lib.upsertItem(paper);
    AttachmentRecord att;
    att.key = "SCRIB001";
    att.parentKey = "PAPER001";
    att.contentType = "application/pdf";
    att.filename = "Scribbles.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    lib.setObjectVersion("SCRIB001", 9);

    REQUIRE(lib.trashAttachment("SCRIB001"));
    CHECK_FALSE(lib.attachment("SCRIB001").has_value());
    CHECK(lib.libraryOf("SCRIB001") == std::optional<int64_t>(kMyLibrary));
    REQUIRE(lib.pendingAttachmentTrashes().size() == 1);

    struct RecordingHttp final : Http {
        std::vector<HttpRequest> seen;
        HttpResponse send(const HttpRequest& req) override {
            seen.push_back(req);
            HttpResponse r;
            r.status = 204;
            r.headers["last-modified-version"] = "10";
            return r;
        }
    } raw;

    WriteGuard guard(
        raw, [&](const std::string&) { return false; }, [&](const std::string&) { return false; }, nullptr, nullptr);
    guard.setLibraries([&](const std::string& k) { return lib.libraryOf(k); }, [](int64_t) { return false; });
    guard.setAttachmentTrashes([&](const std::string& k) -> std::optional<int64_t> {
        if (auto t = lib.pendingAttachmentTrash(k)) return t->version;
        return std::nullopt;
    });

    // Guard refuses wrong version, non-deleted body, unqueued key, and hard DELETE.
    HttpRequest badVer;
    badVer.method = "PATCH";
    badVer.url = "https://api.zotero.org/users/1/items/SCRIB001";
    badVer.headers = {{"If-Unmodified-Since-Version", "8"}};
    badVer.body = R"({"deleted":1})";
    CHECK(guard.send(badVer).curlCode == -1);
    HttpRequest badKey = badVer;
    badKey.url = "https://api.zotero.org/users/1/items/PAPER001";
    badKey.headers = {{"If-Unmodified-Since-Version", "9"}};
    CHECK(guard.send(badKey).curlCode == -1);
    HttpRequest badDel = badVer;
    badDel.method = "DELETE";
    badDel.headers = {{"If-Unmodified-Since-Version", "9"}};
    badDel.body.clear();
    CHECK(guard.send(badDel).curlCode == -1);
    CHECK(raw.seen.empty());

    // SyncEngine pushes the queued trash cleanly and clears the pending row.
    ZoteroApi api(guard, 1, "secret");
    SyncEngine engine(api, lib);
    CHECK(engine.pendingChanges() == 1);
    const SyncReport rep = engine.push();
    CHECK_FALSE(rep.error.has_value());
    REQUIRE(raw.seen.size() == 1);
    CHECK(raw.seen[0].method == "PATCH");
    CHECK(raw.seen[0].url == "https://api.zotero.org/users/1/items/SCRIB001");
    CHECK(lib.pendingAttachmentTrashes().empty());
    CHECK(engine.pendingChanges() == 0);
}

TEST_CASE("scribble drawer: fixed A4 page does not stretch on Expand and scrolls via Swipe Up/Down") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);

    ScribbleDoc doc;
    doc.pages.push_back(ScribblePage{"p1", ScribbleGrid::Dots, {}, ScribblePageSize::A4, 100});
    ScribblePageSize changedTo = ScribblePageSize::A4;
    ScribbleDrawer::Callbacks cb;
    cb.onDefaultSizeChanged = [&](ScribblePageSize sz) { changedTo = sz; };

    ScribbleDrawer drawer(doc, std::move(cb), true, false, ScribblePageSize::A4);
    const int pageHBefore = drawer.pagePixelHeight();
    CHECK(pageHBefore > drawer.canvasRect().h);
    CHECK(drawer.maxScrollY() > 0);
    CHECK(drawer.scrollY() == 0);

    // Draw a vertical stroke near the top of the A4 page.
    const Rect cv = drawer.canvasRect();
    const Point p0{cv.x + 200, cv.y + 100};
    const Point p1{cv.x + 200, cv.y + 300};
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Down, p0), nav));
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Move, p1), nav));
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Up, p1), nav));
    REQUIRE(drawer.doc().pages[0].strokes.size() == 1);
    const float y0Before = drawer.doc().pages[0].strokes[0].pts.front().y;
    const float y1Before = drawer.doc().pages[0].strokes[0].pts.back().y;

    // Expand drawer (↕): fixed page height stays identical (no stretching!) while more of the page becomes visible.
    const int canvasHBefore = drawer.canvasRect().h;
    drawer.onGesture(tapAt(drawer.expandRect().center()), nav);
    CHECK(drawer.expanded());
    CHECK(drawer.canvasRect().h > canvasHBefore);
    CHECK(drawer.pagePixelHeight() == pageHBefore);
    CHECK(drawer.doc().pages[0].strokes[0].pts.front().y == doctest::Approx(y0Before));
    CHECK(drawer.doc().pages[0].strokes[0].pts.back().y == doctest::Approx(y1Before));

    // Swipe Up scrolls down the fixed A4 page; Swipe Down scrolls back up.
    const Point mid = drawer.canvasRect().center();
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x, mid.y - 200}, mid, Direction::Up}, nav);
    CHECK(drawer.scrollY() > 0);
    const int scrolledY = drawer.scrollY();
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x, mid.y + 200}, mid, Direction::Down}, nav);
    CHECK(drawer.scrollY() < scrolledY);

    // Swipe Left/Right navigates between existing scratch pages (without accidentally creating new ones).
    drawer.onGesture(tapAt(drawer.addPageRect().center()), nav);  // creates page 2
    REQUIRE(drawer.pageCount() == 2);
    CHECK(drawer.currentPage1Based() == 2);
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x + 200, mid.y}, mid, Direction::Right}, nav);
    CHECK(drawer.currentPage1Based() == 1);
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x - 200, mid.y}, mid, Direction::Left}, nav);
    CHECK(drawer.currentPage1Based() == 2);
    // Swipe Left on last page stays on page 2 (does not auto-create page 3).
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x - 200, mid.y}, mid, Direction::Left}, nav);
    CHECK(drawer.pageCount() == 2);
    CHECK(drawer.currentPage1Based() == 2);
    drawer.onGesture(Gesture{GestureType::Swipe, {mid.x + 200, mid.y}, mid, Direction::Right}, nav);
    CHECK(drawer.currentPage1Based() == 1);

    // Overflow menu Row 1 cycles Page size (A4 -> Letter), re-projects strokes without stretching, and notifies callback.
    drawer.onGesture(tapAt(drawer.moreRect().center()), nav);
    drawer.onGesture(tapAt(drawer.overflowRowRect(1).center()), nav);
    CHECK(drawer.currentPageSize() == ScribblePageSize::Letter);
    CHECK(changedTo == ScribblePageSize::Letter);
    const double a4Aspect = scribblePageDims(ScribblePageSize::A4).aspect();
    const double letterAspect = scribblePageDims(ScribblePageSize::Letter).aspect();
    CHECK(drawer.doc().pages[0].strokes[0].pts.back().y ==
          doctest::Approx(static_cast<float>(y1Before * (a4Aspect / letterAspect))).epsilon(0.01));
}

TEST_CASE("scribble drawer: opens last modified page by default and jumps to page by number via GoToPageScreen") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord paper;
    paper.key = "PAPERJMP";
    paper.itemType = "journalArticle";
    paper.title = "Multi-page Scratchpad Paper";
    lib.upsertItem(paper);
    AttachmentRecord att;
    att.key = "PDFJMP01";
    att.parentKey = "PAPERJMP";
    att.contentType = "application/pdf";
    att.filename = "paper.pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);

    ScribbleDoc doc;
    for (int i = 1; i <= 6; ++i) {
        ScribblePage pg;
        pg.id = "p" + std::to_string(i);
        pg.size = ScribblePageSize::A4;
        pg.modifiedMs = (i == 4) ? 900000 : (1000 * i);  // page 4 was edited most recently!
        pg.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.1f}, {0.3f, 0.2f}}});
        doc.pages.push_back(std::move(pg));
    }
    lib.saveScribbleDoc("PAPERJMP", "SCRIBJMP", kMyLibrary, serializeScribbleDoc(doc), false, 900000);

    auto row = lib.rowFor("PAPERJMP");
    REQUIRE(row);
    FakeNav nav(lib);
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

    // Opening Scratch without a pin jumps straight to last modified page (page 4 of 6).
    reader->onGesture(tapAt(reader->scratchRect().center()), nav);
    REQUIRE(reader->scribbleOpen());
    REQUIRE(reader->scribbleDrawer()->currentPage1Based() == 4);

    // Tapping the "4/6" counter pushes GoToPageScreen; entering "2" + Go jumps to page 2!
    const size_t pushedBefore = nav.pushed.size();
    reader->onGesture(tapAt(reader->scribbleDrawer()->pageNumRect().center()), nav);
    REQUIRE(nav.pushed.size() == pushedBefore + 1);
    auto* goScreen = dynamic_cast<GoToPageScreen*>(nav.pushed.back().get());
    REQUIRE(goScreen != nullptr);
    goScreen->onGesture(tapAt(GoToPageScreen::keyRect("2").center()), nav);
    goScreen->onGesture(tapAt(GoToPageScreen::keyRect("Go").center()), nav);
    CHECK(reader->scribbleDrawer()->currentPage1Based() == 2);
}

TEST_CASE("scribble_pdf: smooth cubic Bezier curves, legacy v1 Half-Letter compatibility, and A4 MediaBox") {
    // Legacy v1 JSON without "size" key parses cleanly as HalfLetter (612 x 396 pt).
    const std::string legacyJson = R"({"v":1,"pages":[{"id":"old","grid":"dots","strokes":[{"t":"pen","c":"#000000","w":3,"p":[0.1,0.2,0.5,0.6]}]}]})";
    const auto legacy = parseScribbleDoc(legacyJson);
    REQUIRE(legacy.has_value());
    REQUIRE(legacy->pages.size() == 1);
    CHECK(legacy->pages[0].size == ScribblePageSize::HalfLetter);

    // Curved stroke exports as smooth PDF cubic Bezier curves ('c') on an A4 MediaBox.
    ScribbleDoc doc;
    ScribblePage pg;
    pg.id = "curve1";
    pg.size = ScribblePageSize::A4;
    pg.modifiedMs = 55555;
    ScribbleStroke st;
    st.tool = ScribbleTool::Pen;
    st.color = "#000000";
    st.width = 2.8f;
    for (int i = 0; i <= 20; ++i) {
        const float t = static_cast<float>(i) / 20.0f;
        st.pts.push_back({0.15f + 0.70f * t, 0.30f + 0.12f * std::sin(t * 6.283185f)});
    }
    pg.strokes.push_back(st);
    doc.pages.push_back(pg);

    const std::string pdf = encodeScribblePdf(doc);
    CHECK(pdf.find("/MediaBox [0 0 595.28 841.89]") != std::string::npos);

    // Decode lossless JSON back and verify size & modifiedMs survive round-trip.
    const auto decoded = decodeScribblePdf(pdf);
    REQUIRE(decoded.has_value());
    REQUIRE(decoded->pages.size() == 1);
    CHECK(decoded->pages[0].size == ScribblePageSize::A4);
    CHECK(decoded->pages[0].modifiedMs == 55555);

    // Smooth path builder emits cubic curves for smooth arcs and preserves sharp cusps.
    std::vector<ScribbleVec2> arc;
    for (int i = 0; i <= 10; ++i) {
        const double a = i * 0.25;
        arc.push_back({100.0 + 40.0 * std::cos(a), 100.0 + 40.0 * std::sin(a)});
    }
    const auto segs = buildSmoothStrokePath(arc);
    int cubics = 0;
    for (const auto& seg : segs)
        if (!seg.line) ++cubics;
    CHECK(cubics >= 8);

    // Sharp V cusp preserves its apex as a crisp line segment.
    const std::vector<ScribbleVec2> sharpV = {{0, 0}, {50, 100}, {100, 0}};
    const auto vSegs = buildSmoothStrokePath(sharpV);
    REQUIRE(vSegs.size() == 2);
    CHECK(vSegs[0].line);
    CHECK(vSegs[0].end.x == doctest::Approx(50.0));
    CHECK(vSegs[0].end.y == doctest::Approx(100.0));
}

TEST_CASE("scribble sync reliability: mid-upload edits stay dirty, WebDAV PATCH + 412 retry, Zotero 412 retry") {
    TempDir tmp("reliability");

    SUBCASE("mid-upload edit keeps dirty = 1 so newer pages are uploaded on the next push") {
        Db db = Db::open(":memory:");
        Library lib(db);
        lib.setLibraryVersion(kMyLibrary, 10);
        ItemRecord item;
        item.key = "PAPER301";
        item.itemType = "journalArticle";
        item.title = "Stochastic Processes";
        lib.upsertItem(item);

        const std::string attKey = lib.ensureScribbleAttachmentKey("PAPER301", kMyLibrary);
        ScribbleDoc doc1;
        ScribblePage p1;
        p1.id = "p1";
        p1.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.4f, 0.5f}}});
        doc1.pages.push_back(p1);
        lib.saveScribbleDoc("PAPER301", attKey, kMyLibrary, serializeScribbleDoc(doc1), true, 1700000010000LL);

        int zipUploads = 0;
        std::vector<std::string> uploadedZips;
        FnHttp inner([&](const HttpRequest& req) -> HttpResponse {
            if (req.method == "POST" && req.url == "https://api.zotero.org/users/42/items") {
                HttpResponse r = jsonResp(200, json{{"successful", {{"0", {{"key", attKey}}}}},
                                                    {"success", {{"0", attKey}}},
                                                    {"unchanged", json::object()},
                                                    {"failed", json::object()}}
                                                   .dump());
                r.headers["last-modified-version"] = "11";
                return r;
            }
            if (req.method == "PUT" && req.url.find(".zip") != std::string::npos) {
                ++zipUploads;
                uploadedZips.push_back(req.body);
                if (zipUploads == 1) {
                    // Simulate user writing Page 2 while Page 1 upload is in flight!
                    ScribbleDoc doc2 = doc1;
                    ScribblePage p2;
                    p2.id = "p2";
                    p2.strokes.push_back(
                        ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.2f, 0.3f}, {0.8f, 0.7f}}});
                    doc2.pages.push_back(p2);
                    lib.saveScribbleDoc("PAPER301", attKey, kMyLibrary, serializeScribbleDoc(doc2), true,
                                        1700000010000LL);  // even same timestamp advances monotonically!
                }
                return FakeHttp::status(201);
            }
            if (req.method == "PUT" && req.url.find(".prop") != std::string::npos) return FakeHttp::status(201);
            if (req.method == "PATCH" && req.url == "https://api.zotero.org/users/42/items/" + attKey) {
                HttpResponse r = FakeHttp::status(204);
                r.headers["last-modified-version"] = std::to_string(11 + zipUploads);
                return r;
            }
            return FakeHttp::status(500);
        });

        WriteGuard guard(inner, [&](const std::string& k) { return lib.annotation(k).has_value(); });
        guard.setLibraries([&](const std::string& k) { return lib.libraryOf(k); },
                           [&](int64_t g) { return lib.libraryEditable(g); });
        guard.setScribbles([&](const std::string& k) { return lib.scribbleByAttachmentKey(k).has_value(); },
                           "https://dav.example.org/dav");

        ZoteroApi api(guard, 42, "secret");
        WebDav dav(guard, "https://dav.example.org/dav", "u", "p");
        SyncEngine engine(api, lib);
        engine.setFileStore(&dav, tmp.path.string());

        // Push 1 uploads Page 1; mid-upload Page 2 edit MUST keep dirty = 1!
        SyncReport rep1 = engine.push();
        REQUIRE_FALSE(rep1.error.has_value());
        REQUIRE(lib.dirtyScribbles(kMyLibrary).size() == 1);
        CHECK_FALSE(lib.dirtyScribbles(kMyLibrary)[0].createdHere);

        // Push 2 uploads the full 2-page PDF and clears dirty = 0.
        SyncReport rep2 = engine.push();
        REQUIRE_FALSE(rep2.error.has_value());
        CHECK(lib.dirtyScribbles(kMyLibrary).empty());
        REQUIRE(uploadedZips.size() == 2);

        auto pageCountOfZip = [](const std::string& zipData) -> int {
            mz_zip_archive z{};
            if (!mz_zip_reader_init_mem(&z, zipData.data(), zipData.size(), 0)) return -1;
            size_t sz = 0;
            void* p = mz_zip_reader_extract_file_to_heap(&z, "Scribbles.pdf", &sz, 0);
            mz_zip_reader_end(&z);
            if (!p) return -1;
            std::string pdf(static_cast<const char*>(p), sz);
            mz_free(p);
            auto d = decodeScribblePdf(pdf);
            return d ? static_cast<int>(d->pages.size()) : -1;
        };
        CHECK(pageCountOfZip(uploadedZips[0]) == 1);
        CHECK(pageCountOfZip(uploadedZips[1]) == 2);
    }

    SUBCASE("WriteGuard allows narrow WebDAV scribble md5+mtime PATCH and blocks invalid shapes") {
        FakeHttp inner;
        std::set<std::string> scribbles{"SCRIB777"};
        std::map<std::string, int64_t> libs{{"SCRIB777", kMyLibrary}, {"OTHER777", kMyLibrary}};
        WriteGuard guard(inner, [](const std::string&) { return false; });
        guard.setLibraries(
            [&](const std::string& k) -> std::optional<int64_t> {
                auto it = libs.find(k);
                return it == libs.end() ? std::nullopt : std::optional<int64_t>{it->second};
            },
            [](int64_t) { return false; });
        guard.setScribbles([&](const std::string& k) { return scribbles.count(k) > 0; },
                           "https://dav.example.org/dav");

        const std::string validBody = json{{"md5", "0123456789abcdef0123456789abcdef"}, {"mtime", 1700000000000LL}}.dump();
        auto sendPatch = [&](const std::string& method, const std::string& key, const std::string& body,
                             bool withVersion = true) {
            HttpRequest r = makeReq(method, "https://api.zotero.org/users/42/items/" + key, body);
            if (withVersion) r.headers.emplace_back("If-Unmodified-Since-Version", "5");
            return guard.send(r);
        };

        inner.expect("PATCH", "https://api.zotero.org/users/42/items/SCRIB777", FakeHttp::status(204));
        CHECK(sendPatch("PATCH", "SCRIB777", validBody).status == 204);

        // Wrong method (PUT), missing version, non-scribble item, bad md5, negative mtime, extra field -> blocked.
        CHECK(blockedByGuard(sendPatch("PUT", "SCRIB777", validBody)));
        CHECK(blockedByGuard(sendPatch("PATCH", "SCRIB777", validBody, false)));
        CHECK(blockedByGuard(sendPatch("PATCH", "OTHER777", validBody)));
        CHECK(blockedByGuard(sendPatch("PATCH", "SCRIB777", json{{"md5", "NOT_VALID_MD5"}, {"mtime", 100}}.dump())));
        CHECK(blockedByGuard(
            sendPatch("PATCH", "SCRIB777", json{{"md5", "0123456789abcdef0123456789abcdef"}, {"mtime", -1}}.dump())));
        CHECK(blockedByGuard(sendPatch(
            "PATCH", "SCRIB777",
            json{{"md5", "0123456789abcdef0123456789abcdef"}, {"mtime", 100}, {"title", "Hijack"}}.dump())));
    }

    SUBCASE("WebDAV metadata PATCH retries once on HTTP 412 after refreshing attachment version") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRecord item;
        item.key = "PAPER302";
        item.itemType = "journalArticle";
        lib.upsertItem(item);

        AttachmentRecord att;
        att.key = "SCRIB302";
        att.parentKey = "PAPER302";
        att.filename = "Scribbles.pdf";
        att.contentType = "application/pdf";
        att.linkMode = "imported_file";
        att.md5 = "11111111111111111111111111111111";
        lib.upsertAttachment(att);
        lib.setObjectVersion("SCRIB302", 5);

        ScribbleDoc doc;
        doc.pages.push_back(ScribblePage{});
        lib.saveScribbleDoc("PAPER302", "SCRIB302", kMyLibrary, serializeScribbleDoc(doc), true, 1700000020000LL);

        FakeHttp inner;
        ZoteroApi api(inner, 42, "secret");
        WebDav dav(inner, "https://dav.example.org/dav", "u", "p");
        SyncEngine engine(api, lib);
        engine.setFileStore(&dav, tmp.path.string());

        inner.expect("PUT", "https://dav.example.org/dav/zotero/SCRIB302.zip", FakeHttp::status(201));
        inner.expect("PUT", "https://dav.example.org/dav/zotero/SCRIB302.prop", FakeHttp::status(201));
        inner.expect("PATCH", "https://api.zotero.org/users/42/items/SCRIB302", FakeHttp::status(412));
        inner.expect("GET", "https://api.zotero.org/users/42/items?itemKey=SCRIB302&format=json&includeTrashed=1",
                     jsonResp(200, json::array({{{"key", "SCRIB302"}, {"version", 9}, {"data", {{"key", "SCRIB302"}}}}}).dump()));
        HttpResponse okPatch = FakeHttp::status(204);
        okPatch.headers["last-modified-version"] = "10";
        inner.expect("PATCH", "https://api.zotero.org/users/42/items/SCRIB302", okPatch);

        SyncReport rep = engine.push();
        REQUIRE_FALSE(rep.error.has_value());
        CHECK(lib.dirtyScribbles(kMyLibrary).empty());
        CHECK(lib.objectVersion("SCRIB302") == 10);
        REQUIRE(inner.sent.size() == 5);
    }

    SUBCASE("Zotero Storage retries once on HTTP 412 with refreshed remote md5 and records new version") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRecord item;
        item.key = "PAPER303";
        item.itemType = "journalArticle";
        lib.upsertItem(item);

        AttachmentRecord att;
        att.key = "SCRIB303";
        att.parentKey = "PAPER303";
        att.filename = "Scribbles.pdf";
        att.contentType = "application/pdf";
        att.linkMode = "imported_file";
        att.md5 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";  // stale local md5
        lib.upsertAttachment(att);
        lib.setObjectVersion("SCRIB303", 14);

        ScribbleDoc doc;
        doc.pages.push_back(ScribblePage{});
        lib.saveScribbleDoc("PAPER303", "SCRIB303", kMyLibrary, serializeScribbleDoc(doc), true, 1700000030000LL);

        FakeHttp inner;
        ZoteroApi api(inner, 42, "secret");
        ZoteroStorage storage(inner, 42, "secret");
        SyncEngine engine(api, lib);
        engine.setFileStore(&storage, tmp.path.string());

        const std::string fileEndpoint = "https://api.zotero.org/users/42/items/SCRIB303/file";
        const std::string s3Url = "https://zoterofilestorage.s3.amazonaws.com/upload/retry412";
        inner.expect("POST", fileEndpoint, FakeHttp::status(412));
        inner.expect(
            "GET", "https://api.zotero.org/users/42/items?itemKey=SCRIB303&format=json&includeTrashed=1",
            jsonResp(200, json::array({{{"key", "SCRIB303"},
                                        {"version", 18},
                                        {"data", {{"key", "SCRIB303"}, {"md5", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}}}}}).dump()));
        inner.expect("POST", fileEndpoint,
                     jsonResp(200, json{{"url", s3Url},
                                        {"contentType", "multipart/form-data; boundary=B"},
                                        {"prefix", "--B\r\n"},
                                        {"suffix", "\r\n--B--\r\n"},
                                        {"uploadKey", "UPL412"}}
                                       .dump()));
        inner.expect("POST", s3Url, FakeHttp::status(201));
        HttpResponse regResp = FakeHttp::status(204);
        regResp.headers["last-modified-version"] = "19";
        inner.expect("POST", fileEndpoint, regResp);

        SyncReport rep = engine.push();
        REQUIRE_FALSE(rep.error.has_value());
        CHECK(lib.dirtyScribbles(kMyLibrary).empty());
        CHECK(lib.objectVersion("SCRIB303") == 19);
        REQUIRE(inner.sent.size() == 5);
        // Second upload authorization used refreshed If-Match header!
        bool sawFreshIfMatch = false;
        for (const auto& [h, v] : inner.sent[2].headers)
            if (h == "If-Match" && v == "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb") sawFreshIfMatch = true;
        CHECK(sawFreshIfMatch);
    }
}

TEST_CASE("scribble sync modes: On close, While writing, and Manual control push triggers and SyncEngine/SyncService") {
    ScopedMetrics sm(kScribe);
    Db db = Db::open(":memory:");
    Library lib(db);
    ItemRecord item;
    item.key = "PAPER400";
    item.itemType = "journalArticle";
    item.title = "Real Analysis";
    lib.upsertItem(item);
    AttachmentRecord att;
    att.key = "ATT00400";
    att.parentKey = "PAPER400";
    att.filename = "analysis.pdf";
    att.contentType = "application/pdf";
    att.linkMode = "imported_file";
    lib.upsertAttachment(att);
    ItemRow row;
    row.key = "PAPER400";
    row.attachmentKey = "ATT00400";
    row.title = "Real Analysis";

    auto makeReader = [&]() {
        return std::make_unique<ReaderScreen>(
            row, "/tmp/analysis.pdf", DocType::Pdf,
            [] {
                return std::make_unique<RenderWorker>([](DocType) {
                    auto e = std::make_unique<FakeEngine>();
                    e->pages = 5;
                    return std::unique_ptr<DocumentEngine>(std::move(e));
                });
            },
            6);
    };

    auto drawOneStroke = [](ReaderScreen& reader, FakeNav& nav) {
        REQUIRE(reader.openScribble(nav));
        const Rect cv = reader.scribbleDrawer()->canvasRect();
        const Point a{cv.x + 120, cv.y + 120}, b{cv.x + 300, cv.y + 180};
        reader.onPen(penEv(PenEvent::Type::Down, a), nav);
        reader.onPen(penEv(PenEvent::Type::Move, b), nav);
        reader.onPen(penEv(PenEvent::Type::Up, b), nav);
        nav.now += ScribbleDrawer::kSaveDebounceMs + 50;
        reader.onTick(nav);
    };

    SUBCASE("On close (default): saves locally while writing with zero pushSoon, pushes on drawer close") {
        FakeNav nav(lib);
        auto reader = makeReader();
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());
        drawOneStroke(*reader, nav);
        CHECK(nav.syncFake.pushes == 0);
        REQUIRE(lib.dirtyScribbles(kMyLibrary).size() == 1);

        reader->closeScribble(nav);
        CHECK(nav.syncFake.pushes == 1);
    }

    SUBCASE("While writing (1): calls pushSoon after debounce while drawer stays open") {
        FakeNav nav(lib);
        AppSettings st = loadSettings(lib, nav.device());
        st.scribbleSyncMode = 1;
        saveSettings(lib, nav.device(), st);

        auto reader = makeReader();
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());
        drawOneStroke(*reader, nav);
        CHECK(nav.syncFake.pushes == 1);
        reader->closeScribble(nav);
        CHECK(nav.syncFake.pushes == 1);
    }

    SUBCASE("Manual (2): never calls pushSoon on save or close, and SyncEngine::push(false) skips scribbles") {
        FakeNav nav(lib);
        AppSettings st = loadSettings(lib, nav.device());
        st.scribbleSyncMode = 2;
        saveSettings(lib, nav.device(), st);

        auto reader = makeReader();
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());
        drawOneStroke(*reader, nav);
        CHECK(nav.syncFake.pushes == 0);
        reader->closeScribble(nav);
        CHECK(nav.syncFake.pushes == 0);
        REQUIRE(lib.dirtyScribbles(kMyLibrary).size() == 1);

        TempDir tmp("manual");
        FakeHttp inner;
        ZoteroApi api(inner, 42, "secret");
        WebDav dav(inner, "https://dav.example.org/dav", "u", "p");
        SyncEngine engine(api, lib);
        engine.setFileStore(&dav, tmp.path.string());

        // Background push (includeScribbles = false) pushes reading positions/highlights normally
        // while skipping dirty Scribbles.pdf completely.
        const int nonScribblePending = engine.pendingChanges(false);
        CHECK(engine.pendingChanges(true) == nonScribblePending + 1);
        if (nonScribblePending > 0) {
            HttpResponse setResp = FakeHttp::status(204);
            setResp.headers["last-modified-version"] = "2";
            inner.expect("POST", "https://api.zotero.org/users/42/settings", setResp);
        }
        SyncReport skipped = engine.push(false);
        REQUIRE_FALSE(skipped.error.has_value());
        for (const auto& sent : inner.sent) CHECK(sent.url.find("/items") == std::string::npos);
        CHECK(engine.pendingChanges(false) == 0);
        CHECK(engine.pendingChanges(true) == 1);
        CHECK(lib.dirtyScribbles(kMyLibrary).size() == 1);
    }

    SUBCASE("SyncService in Manual mode skips Scribbles.pdf on pushSoon and uploads on manual syncNow") {
        TempDir tmp("svc-manual");
        const std::string dbPath = (tmp.path / "lib.sqlite").string();
        std::string attKey;
        {
            Db diskDb = Db::open(dbPath);
            Library diskLib(diskDb);
            diskLib.setLibraryVersion(kMyLibrary, 10);
            ItemRecord it;
            it.key = "PAPER401";
            it.itemType = "journalArticle";
            diskLib.upsertItem(it);
            attKey = diskLib.ensureScribbleAttachmentKey("PAPER401", kMyLibrary);
            ScribbleDoc d;
            ScribblePage p;
            p.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.5f, 0.5f}}});
            d.pages.push_back(p);
            diskLib.saveScribbleDoc("PAPER401", attKey, kMyLibrary, serializeScribbleDoc(d), true, 1700000040000LL);
        }

        std::atomic<int> itemPosts{0}, davPuts{0}, itemPatches{0};
        SyncDeps deps;
        deps.dbPath = dbPath;
        deps.filesDir = (tmp.path / "files").string();
        deps.config.userId = 42;
        deps.config.apiKey = "secret";
        deps.config.webdavUrl = "https://dav.example.org/dav";
        deps.config.webdavUser = "u";
        deps.config.webdavPassword = "p";
        deps.intervalMinutes = 0;
        deps.scribbleSyncMode = 2;  // Manual only
        deps.pushDelayMs = 20;
        deps.makeHttp = [&]() {
            return std::make_unique<FnHttp>([&](const HttpRequest& req) -> HttpResponse {
                if (req.method == "POST" && req.url == "https://api.zotero.org/users/42/items") {
                    ++itemPosts;
                    HttpResponse r = jsonResp(200, json{{"successful", {{"0", {{"key", attKey}}}}},
                                                        {"success", {{"0", attKey}}},
                                                        {"unchanged", json::object()},
                                                        {"failed", json::object()}}
                                                       .dump());
                    r.headers["last-modified-version"] = "11";
                    return r;
                }
                if (req.method == "PUT" && req.url.find("dav.example.org") != std::string::npos) {
                    ++davPuts;
                    return FakeHttp::status(201);
                }
                if (req.method == "PATCH" && req.url == "https://api.zotero.org/users/42/items/" + attKey) {
                    ++itemPatches;
                    HttpResponse r = FakeHttp::status(204);
                    r.headers["last-modified-version"] = "12";
                    return r;
                }
                if (req.method == "GET" && req.url.find("/groups?format=versions") != std::string::npos) {
                    return jsonResp(200, "{}");
                }
                if (req.method == "GET" && req.url.find("/deleted?") != std::string::npos) {
                    HttpResponse r = jsonResp(200, R"({"collections":[],"items":[],"settings":[]})");
                    r.headers["last-modified-version"] = "12";
                    return r;
                }
                if (req.method == "GET") {
                    HttpResponse r = jsonResp(200, "{}");
                    r.headers["last-modified-version"] = "12";
                    return r;
                }
                return FakeHttp::status(204);
            });
        };

        SyncService svc(std::move(deps));
        svc.start();
        // pushSoon() in Manual mode must NOT upload Scribbles.pdf.
        svc.pushSoon();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(itemPosts.load() == 0);
        CHECK(davPuts.load() == 0);
        CHECK(itemPatches.load() == 0);

        // Explicit manual syncNow() DOES upload Scribbles.pdf (POST + PUT .zip + PUT .prop + PATCH).
        svc.syncNow();
        bool finished = false;
        for (int i = 0; i < 100 && !finished; ++i) {
            SyncEvent ev;
            while (svc.poll(ev)) {
                if (ev.kind == SyncEvent::Kind::SyncFinished) finished = true;
            }
            if (!finished) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        svc.stop();
        REQUIRE(finished);
        CHECK(itemPosts.load() == 1);
        CHECK(davPuts.load() == 2);
        CHECK(itemPatches.load() == 1);
        Db verifyDb = Db::open(dbPath);
        Library verifyLib(verifyDb);
        CHECK(verifyLib.dirtyScribbles(kMyLibrary).empty());
    }
}

TEST_CASE("scribble data-loss safeguards: remote undownloaded, unreadable local, empty close, and legacy WebDAV recovery") {
    ScopedMetrics sm(kScribe);
    TempDir tmp("safeguards");

    auto makePaper = [](Library& lib, const std::string& itemKey, const std::string& pdfKey) {
        ItemRecord item;
        item.key = itemKey;
        item.itemType = "journalArticle";
        item.title = "Protected Paper";
        lib.upsertItem(item);
        AttachmentRecord pdf;
        pdf.key = pdfKey;
        pdf.parentKey = itemKey;
        pdf.filename = "paper.pdf";
        pdf.contentType = "application/pdf";
        pdf.linkMode = "imported_file";
        lib.upsertAttachment(pdf);
        ItemRow row;
        row.key = itemKey;
        row.attachmentKey = pdfKey;
        row.title = item.title;
        return row;
    };

    auto makeReader = [](const ItemRow& row) {
        return std::make_unique<ReaderScreen>(
            row, "/tmp/paper.pdf", DocType::Pdf,
            [] {
                return std::make_unique<RenderWorker>([](DocType) {
                    auto e = std::make_unique<FakeEngine>();
                    e->pages = 5;
                    return std::unique_ptr<DocumentEngine>(std::move(e));
                });
            },
            6);
    };

    SUBCASE("undownloaded remote Scribbles.pdf refuses blank drawer, never trashes, and auto-opens once downloaded") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRow row = makePaper(lib, "PAPER501", "ATT00501");

        AttachmentRecord scr;
        scr.key = "SCRIB501";
        scr.parentKey = "PAPER501";
        scr.filename = "Scribbles.pdf";
        scr.contentType = "application/pdf";
        scr.linkMode = "imported_file";
        scr.md5 = "0123456789abcdef0123456789abcdef";
        scr.state = AttachmentRecord::State::Remote;
        lib.upsertAttachment(scr);
        lib.setObjectVersion("SCRIB501", 25);

        FakeNav nav(lib);
        auto reader = makeReader(row);
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());

        // Tapping Scratch while Scribbles.pdf is still Remote refuses to open a blank doc,
        // triggers a download, and leaves the remote attachment completely untouched.
        CHECK_FALSE(reader->openScribble(nav));
        CHECK_FALSE(reader->scribbleOpen());
        CHECK(nav.syncFake.opened.size() == 1);
        CHECK(lib.pendingAttachmentTrashes(kMyLibrary).empty());
        REQUIRE(lib.scribbleAttachmentFor("PAPER501").has_value());
        CHECK(nav.toasts.back().find("Downloading Scribbles.pdf") != std::string::npos);

        // Once the multi-page Scribbles.pdf finishes downloading, onSyncEvent auto-opens it intact!
        ScribbleDoc remoteDoc;
        ScribblePage p1, p2;
        p1.id = "p1";
        p1.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.5f, 0.6f}}});
        p2.id = "p2";
        p2.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.2f, 0.3f}, {0.7f, 0.8f}}});
        remoteDoc.pages = {p1, p2};
        const fs::path pdfPath = tmp.path / "SCRIB501_Scribbles.pdf";
        {
            const std::string bytes = encodeScribblePdf(remoteDoc);
            std::ofstream out(pdfPath, std::ios::binary);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        lib.setFileState("SCRIB501", AttachmentRecord::State::Local, pdfPath.string());

        SyncEvent fin;
        fin.kind = SyncEvent::Kind::DownloadFinished;
        fin.itemKey = "PAPER501";
        fin.attachmentKey = "SCRIB501";
        reader->onSyncEvent(fin, nav);
        REQUIRE(reader->scribbleOpen());
        CHECK(reader->scribbleDrawer()->pageCount() == 2);
        CHECK(lib.pendingAttachmentTrashes(kMyLibrary).empty());
    }

    SUBCASE("unreadable local Scribbles.pdf is kept safe and never overwritten or trashed") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRow row = makePaper(lib, "PAPER502", "ATT00502");

        const fs::path badPath = tmp.path / "corrupt.pdf";
        {
            std::ofstream out(badPath, std::ios::binary);
            out << "%PDF-1.4\nnot a scribble pdf\n%%EOF\n";
        }
        AttachmentRecord scr;
        scr.key = "SCRIB502";
        scr.parentKey = "PAPER502";
        scr.filename = "Scribbles.pdf";
        scr.contentType = "application/pdf";
        scr.linkMode = "imported_file";
        scr.md5 = md5OfFile(badPath.string());
        scr.state = AttachmentRecord::State::Local;
        scr.localPath = badPath.string();
        lib.upsertAttachment(scr);
        lib.setObjectVersion("SCRIB502", 30);

        FakeNav nav(lib);
        auto reader = makeReader(row);
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());

        CHECK_FALSE(reader->openScribble(nav));
        CHECK_FALSE(reader->scribbleOpen());
        CHECK(lib.pendingAttachmentTrashes(kMyLibrary).empty());
        CHECK(nav.toasts.back().find("kept safe") != std::string::npos);
    }

    SUBCASE("closing an emptied synced Scribbles.pdf never silently trashes it in Zotero") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRow row = makePaper(lib, "PAPER503", "ATT00503");

        ScribbleDoc doc;
        ScribblePage p1;
        p1.id = "p1";
        p1.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.5f, 0.6f}}});
        doc.pages.push_back(p1);
        lib.saveScribbleDoc("PAPER503", "SCRIB503", kMyLibrary, serializeScribbleDoc(doc), true, 1700000050000LL);
        lib.markScribbleSynced("PAPER503", "SCRIB503", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1700000050000LL, 40,
                               "/tmp/s.pdf");

        FakeNav nav(lib);
        auto reader = makeReader(row);
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());
        REQUIRE(reader->openScribble(nav));

        // Erase the single stroke via Undo/eraser and close the drawer: synced remote attachment
        // MUST NOT be queued for Zotero Trash automatically.
        const Rect cv = reader->scribbleDrawer()->canvasRect();
        const Point a{cv.x + static_cast<int>(cv.w * 0.10), cv.y + static_cast<int>(cv.h * 0.20)};
        const Point b{cv.x + static_cast<int>(cv.w * 0.50), cv.y + static_cast<int>(cv.h * 0.60)};
        reader->onPen(penEv(PenEvent::Type::Down, a, true), nav);
        reader->onPen(penEv(PenEvent::Type::Move, b, true), nav);
        reader->onPen(penEv(PenEvent::Type::Up, b, true), nav);
        reader->closeScribble(nav);

        CHECK(lib.pendingAttachmentTrashes(kMyLibrary).empty());
        CHECK(lib.scribbleAttachmentFor("PAPER503").has_value());
    }

    SUBCASE("legacy WebDAV Scribbles.pdf with empty a.md5 recovers via .prop hash and survives empty-md5 pull") {
        // 1. WebDav::download verifies against <key>.prop's <hash> when a.md5 is empty.
        ScribbleDoc doc;
        ScribblePage p1, p2, p3;
        p1.id = "p1";
        p1.strokes.push_back(ScribbleStroke{ScribbleTool::Pen, "#000000", 3.0f, {{0.1f, 0.2f}, {0.4f, 0.5f}}});
        p2.id = "p2";
        p3.id = "p3";
        doc.pages = {p1, p2, p3};
        const std::string pdfBytes = encodeScribblePdf(doc);
        const fs::path srcPdf = tmp.path / "legacy_src.pdf";
        {
            std::ofstream out(srcPdf, std::ios::binary);
            out.write(pdfBytes.data(), static_cast<std::streamsize>(pdfBytes.size()));
        }
        const std::string realMd5 = md5OfFile(srcPdf.string());

        mz_zip_archive z{};
        REQUIRE(mz_zip_writer_init_heap(&z, 0, pdfBytes.size() + 1024));
        REQUIRE(mz_zip_writer_add_mem(&z, "Scribbles.pdf", pdfBytes.data(), pdfBytes.size(), MZ_DEFAULT_COMPRESSION));
        void* zbuf = nullptr;
        size_t zsz = 0;
        REQUIRE(mz_zip_writer_finalize_heap_archive(&z, &zbuf, &zsz));
        std::string zipBytes(static_cast<const char*>(zbuf), zsz);
        mz_free(zbuf);
        mz_zip_writer_end(&z);

        FnHttp http([&](const HttpRequest& req) -> HttpResponse {
            if (req.url.find("SCRIB504.prop") != std::string::npos)
                return jsonResp(200, "<properties version=\"1\"><mtime>1700000060000</mtime><hash>" + realMd5 +
                                         "</hash></properties>");
            if (req.url.find("SCRIB504.zip") != std::string::npos) {
                if (!req.outFile.empty()) {
                    std::ofstream out(req.outFile, std::ios::binary);
                    out.write(zipBytes.data(), static_cast<std::streamsize>(zipBytes.size()));
                }
                return FakeHttp::status(200);
            }
            return FakeHttp::status(404);
        });
        WebDav dav(http, "https://dav.example.org/dav", "u", "p");
        AttachmentRecord legacyAtt;
        legacyAtt.key = "SCRIB504";
        legacyAtt.parentKey = "PAPER504";
        legacyAtt.filename = "Scribbles.pdf";
        legacyAtt.contentType = "application/pdf";
        legacyAtt.linkMode = "imported_file";
        legacyAtt.md5 = "";  // empty md5 from pre-0.18.13 WebDAV!
        UserError err;
        REQUIRE(dav.download(legacyAtt, (tmp.path / "files").string(), &err));
        const fs::path recovered = tmp.path / "files" / "SCRIB504" / "Scribbles.pdf";
        REQUIRE(fs::exists(recovered));
        std::ifstream rin(recovered, std::ios::binary);
        std::string recBytes((std::istreambuf_iterator<char>(rin)), std::istreambuf_iterator<char>());
        const auto recDoc = decodeScribblePdf(recBytes);
        REQUIRE(recDoc.has_value());
        CHECK(recDoc->pages.size() == 3);

        // 2. SyncEngine::pull receiving incoming.md5 == "" preserves our local Scribbles.pdf and scribble_docs.
        Db db = Db::open(":memory:");
        Library lib(db);
        makePaper(lib, "PAPER504", "ATT00504");
        lib.saveScribbleDoc("PAPER504", "SCRIB504", kMyLibrary, serializeScribbleDoc(doc), false, 1700000060000LL);
        lib.markScribbleSynced("PAPER504", "SCRIB504", realMd5, 1700000060000LL, 10, recovered.string());

        FakeHttp pullHttp;
        ZoteroApi api(pullHttp, 42, "secret");
        SyncEngine engine(api, lib);

        HttpResponse emptyCol = jsonResp(200, "{}");
        emptyCol.headers["last-modified-version"] = "11";
        pullHttp.expect("GET", "https://api.zotero.org/users/42/collections?since=0&format=versions", emptyCol);
        HttpResponse vers = jsonResp(200, json{{"SCRIB504", 11}}.dump());
        vers.headers["last-modified-version"] = "11";
        pullHttp.expect("GET",
                        "https://api.zotero.org/users/42/items?since=0&format=versions&includeTrashed=1&itemType=-annotation",
                        vers);
        HttpResponse items = jsonResp(
            200, json::array({{{"key", "SCRIB504"},
                               {"version", 11},
                               {"data",
                                {{"key", "SCRIB504"},
                                 {"version", 11},
                                 {"itemType", "attachment"},
                                 {"parentItem", "PAPER504"},
                                 {"linkMode", "imported_file"},
                                 {"title", "Scribbles"},
                                 {"filename", "Scribbles.pdf"},
                                 {"contentType", "application/pdf"},
                                 {"md5", ""}}}}})
                     .dump());
        items.headers["last-modified-version"] = "11";
        pullHttp.expect("GET", "https://api.zotero.org/users/42/items?itemKey=SCRIB504&format=json&includeTrashed=1",
                        items);
        HttpResponse del = jsonResp(200, R"({"collections":[],"items":[],"settings":[]})");
        del.headers["last-modified-version"] = "11";
        pullHttp.expect("GET", "https://api.zotero.org/users/42/deleted?since=0", del);
        HttpResponse set = jsonResp(200, "{}");
        set.headers["last-modified-version"] = "11";
        pullHttp.expect("GET", "https://api.zotero.org/users/42/settings?since=0", set);

        SyncReport rep = engine.pull(nullptr);
        REQUIRE_FALSE(rep.error.has_value());
        CHECK(fs::exists(recovered));
        REQUIRE(lib.scribbleDoc("PAPER504").has_value());
        const auto afterAtt = lib.scribbleAttachmentFor("PAPER504");
        REQUIRE(afterAtt.has_value());
        CHECK(afterAtt->state == AttachmentRecord::State::Local);
        CHECK(afterAtt->md5 == realMd5);
    }

    SUBCASE("empty-md5 attachment confirmed NotOnServer (404) allows opening a fresh scratchpad") {
        Db db = Db::open(":memory:");
        Library lib(db);
        ItemRow row = makePaper(lib, "PAPER505", "ATT00505");

        AttachmentRecord scr;
        scr.key = "SCRIB505";
        scr.parentKey = "PAPER505";
        scr.filename = "Scribbles.pdf";
        scr.contentType = "application/pdf";
        scr.linkMode = "imported_file";
        scr.md5 = "";
        scr.state = AttachmentRecord::State::Remote;
        lib.upsertAttachment(scr);
        lib.setObjectVersion("SCRIB505", 5);

        FakeNav nav(lib);
        auto reader = makeReader(row);
        reader->onShow(nav);
        for (int i = 0; i < 40 && !reader->ready(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            reader->onTick(nav);
        }
        REQUIRE(reader->ready());

        CHECK_FALSE(reader->openScribble(nav));
        SyncEvent notFound;
        notFound.kind = SyncEvent::Kind::DownloadFinished;
        notFound.itemKey = "PAPER505";
        notFound.attachmentKey = "SCRIB505";
        notFound.error = UserError{ErrorKind::NotOnServer, "Not on server", "HTTP 404"};
        reader->onSyncEvent(notFound, nav);
        CHECK(reader->scribbleOpen());
        CHECK(reader->scribbleDrawer()->pageCount() == 1);
    }
}

TEST_CASE("scribble drawer: pen side button defaults to Eraser, cycles in overflow menu, and switches tool per stroke") {
    Db db = Db::open(":memory:");
    Library lib(db);
    FakeNav nav(lib);
    ScribbleDoc doc;
    ScribbleDrawer::Callbacks cb;
    std::vector<ScribbleDrawer::Tool> savedTools;
    cb.onSideButtonChanged = [&](ScribbleDrawer::Tool t) { savedTools.push_back(t); };

    ScribbleDrawer drawer(doc, cb, true, false);
    CHECK(drawer.tool() == ScribbleDrawer::Tool::Pen);
    CHECK(drawer.sideButtonTool() == ScribbleDrawer::Tool::Eraser);

    const Rect sheet = drawer.pageSheetRect();
    const Point a{sheet.x + 120, sheet.y + 120};
    const Point b{sheet.x + 260, sheet.y + 120};
    auto penEv = [](PenEvent::Type t, Point p, bool button = false) {
        PenEvent e;
        e.type = t;
        e.pos = p;
        e.button = button;
        return e;
    };

    // Draw one normal Pen stroke.
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Down, a, false), nav));
    drawer.onPen(penEv(PenEvent::Type::Move, b, false), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, b, false), nav);
    REQUIRE(drawer.doc().pages[0].strokes.size() == 1);
    CHECK(drawer.doc().pages[0].strokes[0].tool == ScribbleTool::Pen);

    // Hold side button (default Eraser): erases the stroke without changing the selected Pen tool!
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Down, {sheet.x + 190, sheet.y + 120}, true), nav));
    drawer.onPen(penEv(PenEvent::Type::Up, {sheet.x + 190, sheet.y + 120}, true), nav);
    CHECK(drawer.doc().pages[0].strokes.empty());
    CHECK(drawer.tool() == ScribbleDrawer::Tool::Pen);

    // Open overflow menu (⋯) and tap Side button row (row 2): cycles Eraser -> Highlighter.
    drawer.onGesture(tapAt(drawer.moreRect().center()), nav);
    drawer.onGesture(tapAt(drawer.overflowRowRect(2).center()), nav);
    CHECK(drawer.sideButtonTool() == ScribbleDrawer::Tool::Highlighter);
    REQUIRE(savedTools.size() == 1);
    CHECK(savedTools[0] == ScribbleDrawer::Tool::Highlighter);
    // Close overflow menu by tapping outside.
    drawer.onGesture(tapAt({sheet.x + 40, sheet.y + 40}), nav);
    REQUIRE_FALSE(drawer.hasModal());

    // Holding side button now draws a Highlighter stroke, then normal pen still draws Pen!
    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Down, a, true), nav));
    drawer.onPen(penEv(PenEvent::Type::Move, b, true), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, b, true), nav);
    REQUIRE(drawer.doc().pages[0].strokes.size() == 1);
    CHECK(drawer.doc().pages[0].strokes[0].tool == ScribbleTool::Highlighter);

    REQUIRE(drawer.onPen(penEv(PenEvent::Type::Down, {a.x, a.y + 60}, false), nav));
    drawer.onPen(penEv(PenEvent::Type::Move, {b.x, b.y + 60}, false), nav);
    drawer.onPen(penEv(PenEvent::Type::Up, {b.x, b.y + 60}, false), nav);
    REQUIRE(drawer.doc().pages[0].strokes.size() == 2);
    CHECK(drawer.doc().pages[0].strokes[1].tool == ScribbleTool::Pen);
}
