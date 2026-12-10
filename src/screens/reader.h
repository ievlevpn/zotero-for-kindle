#pragma once
// The reader (spec §6.3): the page, and a small footer (chapter + time left; percentage or
// page). Taps on the outer 30% turn pages, swipes too; the middle opens the menus. Pages come
// from a RenderWorker; the UI thread only blits them. A long-press selects text (drag to extend);
// the annotation bar over it saves a highlight, underline or note (Plan 5).

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>

#include "docs/render_worker.h"
#include "screens/plugin_confirm.h"
#include "screens/plugin_result.h"
#include "screens/screen.h"
#include "ui/text_field.h"

namespace zk {

class ReaderMenus;
class Lipc;
class AnnotationBar;
class AnnotationEditor;
class NotePopup;
class ScribbleDrawer;
struct ScribbleDoc;

class ReaderScreen final : public Screen {
public:
    using WorkerFactory = std::function<std::unique_ptr<RenderWorker>()>;

    ReaderScreen(ItemRow row, std::string path, DocType type, WorkerFactory makeWorker, int flashEvery,
                 Lipc* lipc = nullptr /* frontlight */);
    ~ReaderScreen() override;

    void draw(Canvas&) override;
    void onGesture(const Gesture&, Nav&) override;
    void onKey(const KeyEvent&, Nav&) override;
    bool onPen(const PenEvent&, Nav&) override;  // strokes it doesn't write with act as a finger
    void onSyncEvent(const SyncEvent&, Nav&) override;
    void onShow(Nav&) override;
    void onTick(Nav&) override;
    // Collects worker events; when not visible (a pushed panel is on top) the page state is kept
    // but nothing is repainted — the reader redraws when it is shown again.
    void pumpEvents(Nav&, bool visible);
    void setSearchListener(std::function<void(uint64_t requestId, const std::vector<SearchHit>&)> f) {
        searchListener_ = std::move(f);
    }
    bool showsTabBar() const override { return false; }
    bool isReading() const override { return true; }
    // Keep fullscreen active while reader menus are open too: toggling PC:N <-> PC:T on menu
    // open/close makes the Kindle WM shift and resize the X11 window by ~100 px, causing a full-
    // screen shifted redraw on every menu tap. Leaving the reader pops ReaderScreen and restores
    // the status bar cleanly.
    bool wantsFullscreen() const override { return fullscreenSetting_ && !error_; }
    bool usesNativeScale() const override { return true; }
    void onResize(Nav&) override;  // turned: the book is laid out for the new page area
    bool landscape() const { return pageArea().w > pageArea().h; }
    bool twoColumns() const { return layout_.columns == 2; }
    void setTwoColumns(bool on, Nav&);  // the Display panel's choice (kept in the settings)
    bool wantsKeyboard() const override;
    KeyboardMode keyboardMode() const override { return KeyboardMode::Handwriting; }

    // "Your computer is on page 47. Go there?" when Zotero's position moved elsewhere since this
    // Kindle last agreed with it; Go jumps there, Stay (or reading on) keeps the Kindle's place.
    std::optional<std::string> positionQuestion() const;
    static Rect positionBannerRect();
    static Rect positionGoRect();
    static Rect positionStayRect();

    // Back after a jump (Contents, search, Notes, Go to, the slider, Zotero's position): the
    // footer offers "‹ Back to page 12" until a few pages are read at the new place.
    std::optional<std::string> backLabel() const;
    static Rect backRect();
    // Bookmarks (on this Kindle only): the page's top-right corner sets or removes one.
    static Rect bookmarkRect();
    bool bookmarked() const;
    // The page number a person sees (1-based) and how many: PDF pages, also in column view, whose
    // pages are views of them.
    int shownPage(int page) const;
    int shownPageCount() const;
    int viewsPerPage() const { return views_; }
    void jumpToHit(const SearchHit&);    // in-book search: to the hit's page (its view, in a PDF)
    std::string linkButtonLabel() const;  // the link pop-up's button: Go to note / Go to page N
    std::vector<TocEntry> bookmarks() const;  // by page, for Contents
    void goToPage(int page);                  // Go to… (a jump)
    void openGoToPage(Nav&);                  // opens GoToPageScreen for this book
    // Links: a tap on one asks the worker what it is; a note, a PDF reference or a web address
    // opens in a pop-up over the bottom of the page (any tap closes it), a jump goes there.
    const std::vector<LinkBox>& links() const { return links_; }
    const std::optional<LinkInfo>& linkPopup() const { return linkPopup_; }
    Rect linkPopupRect() const;
    Rect linkButtonRect() const;  // "Go to note" / "Go to page N"; empty when there's nothing to go to
    // Turning on past the last page of a book not read yet: a pop-up offering Mark as read. Any
    // gesture closes it; its button marks the item read.
    bool endPrompt() const { return endPrompt_; }
    Rect endPromptRect() const;
    Rect endPromptButtonRect() const;
    bool turning() const { return turning_; }
    bool midTurn() const override { return turning_; }

    static Rect pageArea();    // default window above the 60 px footer (1236 × 1487 on the PW5)
    static Rect footerArea();  // the 60 px below it
    bool hideFooter() const { return hideFooterSetting_; }
    bool footerVisible() const { return !hideFooterSetting_; }
    Rect activePageArea() const;  // full window when hideFooter is on, else pageArea()
    bool scribbleAvailable() const { return scribbleControls(); }
    void openScratch(Nav&);       // from ReaderMenus: closes menus and opens the Scratchpad drawer
    static Rect backPillRect();
    static Rect backPillHitRect();
    bool backPillShown() const;
    static Rect undoPillRect();
    static Rect undoPillHitRect();
    bool undoPillShown() const;

    int page() const { return page_; }
    bool ready() const { return image_ != nullptr; }
    const std::vector<HighlightBox>& highlights() const { return highlights_; }
    const std::optional<UserError>& error() const { return error_; }
    std::string footerLeft() const;
    std::string footerRight() const;

    // Used by the menus and panels (Tasks 8–11).
    RenderWorker* worker() { return worker_.get(); }
    const ItemRow& row() const { return row_; }
    DocType type() const { return type_; }
    // A web snapshot (ItemRow::badge "WEB"), read in the EPUB engine: no highlights (the selection
    // bar offers Search), and its place is kept on this Kindle only (not sent to Zotero).
    bool webPage() const { return web_; }
    // A book of a group library the Kindle may not change (read-only, or switched off meanwhile):
    // as a web snapshot, the selection bar offers Search and plugin actions only, and the first try
    // at marking anything (a selection, an area, a note, the pen) says "This group library is
    // read-only". Annotations there, and other members' anywhere, open as a "by Anna" line.
    bool readOnlyLibrary() const { return readOnly_ && !preview_; }
    // Whether a preview may be highlighted and saved back to the plugin (zk.reader.open `save`).
    enum class PreviewSaveMode { None, Allow, Prompt };
    struct PreviewCloseResult {
        std::string action;  // "" when saveMode == None; else "close", "save", or "discard"
        std::vector<AnnotationRecord> annotations;
    };
    // A preview (zk.reader.open, 0.9): a document that isn't in the library. When `saveMode` is
    // None (default), nothing is marked (no highlights, notes, ink or bookmarks). With Allow or
    // Prompt, temporary highlights/notes live in memory while the preview is open, menus offer a
    // Save button, and Back asks Save/Discard (when annotated, or always under Prompt).
    struct PreviewMode {
        std::string position;  // where to open ("" the start)
        std::string url;       // where it came from ("" an html document), for plugin actions
        std::function<void(const std::string& position)> savePosition;
        std::function<void()> closed;
        PreviewSaveMode saveMode = PreviewSaveMode::None;
        std::function<void(PreviewCloseResult)> closedWithResult;
    };
    void setPreview(PreviewMode m) {
        preview_ = std::move(m);
        readOnly_ = true;
    }
    bool preview() const { return preview_.has_value(); }
    bool previewCanSave() const { return preview_ && preview_->saveMode != PreviewSaveMode::None; }
    const std::vector<AnnotationRecord>& previewAnnotations() const { return previewAnnotations_; }
    const PluginConfirm* previewClosePrompt() const { return previewClosePrompt_.get(); }
    void savePreviewAndClose(Nav&);
    void requestPreviewClose(Nav&);
    int pageCount() const { return pageCount_; }
    const std::vector<TocEntry>& toc() const { return toc_; }
    const std::string& chapter() const { return chapter_; }
    const DocPosition& position() const { return position_; }
    Layout layout() const { return layout_; }
    void applyLayout(const Layout&, Nav&);
    void turnTo(int page);
    void jumpTo(const DocPosition&);            // from Contents (menus close)
    void jumpToToc(const TocEntry&);            // from Contents: keeps exact PDF column/slice view
    void jumpToAnnotation(const AnnotationRecord&);  // from Notes
    void closeMenus(Nav&);
    bool menusOpen() const { return menus_ != nullptr; }
    ReaderMenus* menus() { return menus_.get(); }

    // Selection mode (Plan 5).
    const std::optional<Selection>& selection() const { return selection_; }
    AnnotationBar* annotationBar() { return bar_.get(); }
    bool noteOpen() const { return note_.has_value(); }
    AnnotationEditor* annotationEditor() { return editor_.get(); }
    Rect noteRect() const { return noteBox_; }  // the note box, above the keyboard as it was when opened
    const PluginResult* pluginResult() const { return result_.get(); }  // a selection action's run

    // Areas (PDF; Zotero `image` annotations): a long press where there's no text and a drag draw
    // one, as do "Mark an area" in the menus (the next drag, over text too) and the pen with its
    // side button held. Saved on lift in the colour used last, then the edit bar opens on it.
    std::optional<Rect> drawnArea() const;  // the rectangle under the finger, while drawn
    bool areaArmed() const { return areaArmed_; }  // "Mark an area": waiting for the drag
    void markArea(Nav&);                           // the menus' "Mark an area" (closes them)
    bool zoomArmed() const { return zoomArmed_; }  // "Zoom area": waiting for the drag
    void zoomArea(Nav&);                           // the menus' "Zoom area" (closes them)
    bool isZoomed() const { return layout_.hasZoom(); }
    void resetZoom(Nav&);
    // Manual PDF margin trim editor: opens on the full uncropped page with an auto-suggested box
    // (or the book's saved box), letting the user drag edges/corners before persisting per book.
    bool trimEditing() const { return trimEditing_; }
    bool trimReady() const { return trimEditing_ && !trimWaitingPage_; }
    void beginTrimEdit(Nav&);
    void cancelTrimEdit(Nav&);
    void applyTrimEdit(Nav&);
    static Rect trimPreviewArea();
    static Rect trimBarRect();
    static Rect trimCancelRect();
    static Rect trimAutoRect();
    static Rect trimFullRect();
    static Rect trimApplyRect();
    Rect trimBoxScreenRect() const;
    std::array<float, 4> trimBoxNormalized() const { return {trimX0_, trimY0_, trimX1_, trimY1_}; }
    static Rect zoomResetRect();     // floating "‹ Back to full page" pill while zoomed in
    static Rect zoomResetHitRect();  // padded hit target around the pill (finger & stylus friendly)
    bool zoomResetShown() const;     // hidden in fullscreen reading so the page stays chrome-free
    bool dragsAtOnce() const override { return areaArmed_ || zoomArmed_; }
    bool dragsAtOnceFrom(Point at) const override;  // also the menus' page slider: dragged, not swiped
    bool fastPartsApart() const override { return areaDrawing_ || (trimEditing_ && trimDrag_ != TrimHandle::None); }
    bool flashesItself() const override { return true; }  // every flashEvery_ turns, as set
    static Rect areaBannerRect();  // "Drag across the area to mark" while armed, at the top of the page
    static Rect areaCancelRect();
    static constexpr int kMinAreaPx = 59;  // ~5 mm at 300 ppi: smaller on either side is a slip
    static constexpr int64_t kAreaFrameMs = 80;  // throttle box-drag refreshes to e-ink DU speed
    // A tap selects an area within ~6 mm of its frame (inside or out); one smaller than ~15 mm on
    // a side anywhere inside. Elsewhere inside, the tap is the page's.
    static constexpr int kAreaFramePx = 71, kSmallAreaPx = 177;

    // Sticky notes (PDF; Zotero `note` annotations): the menus' "Add note", then a tap on the page
    // opens the note box with the keyboard; Return with text saves a note there (the tap its
    // top-left corner) in the colour used last. A tap within ~9 mm of a note's icon opens its
    // pop-up (Edit, Delete, Close), before any area or highlight there.
    bool noteArmed() const { return noteArmed_; }  // "Add note": waiting for the tap
    void addNote(Nav&);                            // the menus' "Add note" (closes them)
    bool placingNote() const { return notePlace_.has_value(); }  // its text being typed
    const NotePopup* notePopup() const { return notePopup_.get(); }
    static constexpr int kNoteReachPx = 107;  // ~9 mm at 300 ppi around the icon

    // Handwriting (PDF, Scribe): strokes wait this long after the last one, then become one
    // Zotero ink annotation (a page turn sends them at once).
    static constexpr int64_t kInkCommitMs = 1500;
    static constexpr int kInkWidthPx = 7;  // the medium pen (default)
    // The pen's widths, thin / medium / thick (Display panel; kept in the library).
    static constexpr int kInkWidthsPx[3] = {4, kInkWidthPx, 11};
    int penWidth() const { return penWidth_; }
    void setPenWidth(int i, Nav&);
    int inkWidthPx() const { return kInkWidthsPx[penWidth_]; }  // about the Scribe wet ink line
    // A pen touch within this box and time, with nothing written before it, is a tap.
    static constexpr int kTapSlopPx = 12;
    static constexpr int64_t kTapMs = 300;
    size_t pendingInkStrokes() const { return inkPending_.size(); }
    // Unified pen action model: both the pen tip and the pen side button can be assigned any action.
    // On EPUBs (which have no Zotero ink), Write is omitted from the UI and acts as Tap.
    enum class PenAction { Write = 0, Tap = 1, Highlight = 2, Underline = 3 };
    static constexpr int penActionCount(bool isPdf) { return isPdf ? 4 : 3; }
    static constexpr PenAction penActionAt(bool isPdf, int slot) {
        return static_cast<PenAction>(isPdf ? slot : slot + 1);
    }
    static constexpr const char* penActionName(PenAction a) {
        switch (a) {
            case PenAction::Write: return "Write";
            case PenAction::Tap: return "Tap";
            case PenAction::Highlight: return "Highlight";
            case PenAction::Underline: return "Underline";
        }
        return "Tap";
    }
    PenAction penAction() const { return penAction_; }
    void setPenAction(PenAction a, Nav&);
    PenAction penButtonAction() const { return penButtonAction_; }
    void setPenButtonAction(PenAction a, Nav&);
    PenAction effectivePenAction(bool button) const {
        const PenAction a = button ? penButtonAction_ : penAction_;
        return (type_ != DocType::Pdf && a == PenAction::Write) ? PenAction::Tap : a;
    }
    bool penWrites() const { return penAction_ == PenAction::Write; }
    void setPenWrites(bool on, Nav& nav) { setPenAction(on ? PenAction::Write : PenAction::Tap, nav); }
    bool penButtonHighlights() const { return penButtonAction_ == PenAction::Highlight; }
    void setPenButtonHighlights(bool on, Nav& nav) {
        setPenButtonAction(on ? PenAction::Highlight : PenAction::Tap, nav);
    }
    // Pen & Highlight controls in the footer (on a Kindle where a pen was used): a colour chip
    // (highlight + ink on PDF, highlight on EPUB; tapped, opens the unified Pen & Highlight popover)
    // and Undo (PDF: the last ink stroke on this page).
    bool penControls() const;
    Rect colourChipRect() const;
    Rect undoRect() const;
    static Rect paletteRect();
    static Rect paletteDot(int row, int i);  // PDF: row 0 highlight (8), row 1 ink (black + 8)
    Rect paletteBounds() const;
    Rect paletteDotRect(int row, int i) const;
    Rect palettePenModeRect(int i) const;     // PDF: 0..3 (Write/Tap/Highlight/Underline), EPUB: 0..2 (Tap/Highlight/Underline)
    Rect paletteSideButtonRect(int i) const;  // PDF: 0..3 (Write/Tap/Highlight/Underline), EPUB: 0..2 (Tap/Highlight/Underline)
    Rect palettePenWidthRect(int i) const;    // PDF: 0 Thin, 1 Medium, 2 Thick
    void choosePaletteColour(int row, int i, Nav&);
    bool paletteOpen() const { return paletteOpen_; }
    const std::string& inkColour() const { return inkColour_; }
    const std::string& highlightColour() const { return colour_; }
    bool canUndoInk() const;
    void undoInk(Nav&);
    bool penSeen() const { return penSeen_; }  // a pen was used here (the Display panel offers the choice)
    bool penOnKindle() const { return penOnKindle_; }  // persisted: a pen has been used on this Kindle
    // On-demand math scratchpad drawer (Scribbles.pdf): shown in the footer on pen-enabled Kindles,
    // large screens (Scribe), or whenever the paper already has scribbles.
    bool scribbleControls() const;
    Rect scratchRect() const;
    Rect pageCounterRect() const;
    bool scribbleOpen() const { return scribble_ != nullptr; }
    int scribblePageCount() const { return scribblePageCount_; }
    ScribbleDrawer* scribbleDrawer() { return scribble_.get(); }
    bool scribblePinArmed() const { return scribblePinArmed_; }
    int scribblePanY() const;
    int maxScribblePanY() const;
    int scribbleSlices() const;
    int scribbleSlice() const { return scribbleSlice_; }
    bool openScribble(Nav&, int page1Based = 0);
    void closeScribble(Nav&);
    void flushScribble();
    void cancelScribbleStroke();
    static Rect noteCancelRect(Rect box);
    static Rect noteSaveRect(Rect box);
    void commitInk();
    // commitInk, then waits (at most `timeoutMs`) until every stroke, area and note is an annotation: before
    // the book closes. Back in the menus and onClose call it; after one wait has given up, the
    // next doesn't wait again (the UI would freeze twice for the same strokes).
    void flushInk(Nav&, int64_t timeoutMs = kInkFlushMs);
    static constexpr int64_t kInkFlushMs = 6000;
    // One annotation holds at most this much: steady writing doesn't become one huge annotation
    // that a touch of the eraser deletes whole (and that Zotero might refuse).
    static constexpr size_t kMaxInkStrokes = 24, kMaxInkPoints = 2000;
    static constexpr int64_t kMaxInkSpanMs = 10000;
    void onHide(Nav& nav) override {
        if (trimEditing_) cancelTrimEdit(nav);
        palmTap_.reset();
        penSelecting_ = false;
        scribblePinArmed_ = false;
        if (scribble_) {
            cancelScribbleStroke();
            flushScribble();
            maybePushScribbleOnClose(nav);
            nav.setSystemInkRect({});
        }
        commitInk();
        dropArea(notePicking_);  // also Add note, and a note's pop-up unless its own + Tag picker covers it
    }
    void onBackground(Nav& nav) override {
        palmTap_.reset();     // a tap just before the power button doesn't turn on the way back
        penSelecting_ = false;  // its lift may never come
        scribblePinArmed_ = false;
        if (scribble_) {
            cancelScribbleStroke();
            flushScribble();
            nav.setSystemInkRect({});
        }
        commitInk();
        dropArea();
        if (worker_) worker_->trimCaches();  // MuPDF's store is refilled when we're back
    }
    void onClose(Nav& nav) override;

private:
    void startSelection(Point at, Nav&);
    void requestSelection(Point to);
    void onSelection(const RenderEvent&, Nav&);
    void onBarTap(Point, Nav&);
    void showBar(Nav&);
    bool openedSent_ = false;    // bookOpened went to the plugins already
    bool finishedSent_ = false;  // bookFinished went to the plugins already
    void saveSelection(const std::string& type, const std::string& comment, Nav&);
    void closeSelection(Nav&);
    bool editAt(Point, Nav&);  // a highlight under (or right next to) the tap: open its editor
    std::string highlightKeyAt(Point) const;       // the highlight editAt would open ("" none)
    const HighlightBox* noteNear(Point) const;     // the note openNoteAt would open
    bool annotationNear(Point) const;              // either: a tap here opens an annotation
    void closeEditor(Nav&);
    void refreshHighlights(Nav&);
    void sendAnnotations(Nav&, bool onlyIfChanged);
    void turn(int delta, Nav&);
    void onPageEvent(const RenderEvent& e, Nav& nav, bool visible);
    void turnWithZoom(int delta, Nav&, float nx0, float ny0, float nx1, float ny1);
    void openMenus(Nav&);
    bool penAllowed() const;
    void onInk(const RenderEvent&, Nav&);
    void eraseAlong(const std::vector<Point>&, Nav&);
    void beginArea(Point from, Point to, Nav&);
    void moveArea(Point to, Nav&);
    void endArea(Point to, Nav&);  // saves it when big enough
    void cancelArea(Nav&);         // armed or drawn: neither any more
    // The same without repainting (the page or screen changes anyway); Add note and a note's pop-up too.
    void dropArea(bool keepNotePopup = false);
    void onArea(const RenderEvent&, Nav&);
    void placeNote(Point, Nav&);                    // the tap after Add note: the note box opens
    void saveNote(const std::string& text, Nav&);  // Return in it (empty: nothing)
    bool openNoteAt(Point, Nav&, bool forcePopup = false);  // a note near the tap: scribble drawer or pop-up
    void onNotePopup(const Gesture&, Nav&);
    void closeNotePopup(Nav&);
    struct ScribbleLoad;
    ScribbleLoad loadScribbleDoc(Nav&);
    void refreshScribbleMeta(Nav&);
    void placeScribblePin(Point, Nav&);
    void syncScribbleSystemInk(Nav&);
    std::string scribblePinSummary(int page1Based) const;
    std::vector<std::string> selectionChips(Nav&, const std::string& first = "") const;

    ItemRow row_;
    std::string path_;
    DocType type_;
    bool web_ = false;
    std::optional<PreviewMode> preview_;
    std::vector<AnnotationRecord> previewAnnotations_;
    int previewAnnSeq_ = 0;
    std::string previewCloseAction_;
    std::unique_ptr<PluginConfirm> previewClosePrompt_;
    bool readOnly_ = false, readOnlyTold_ = false;  // a read-only group's book; its toast was shown
    // readOnly_: says so (always, or only the first time) and returns true.
    bool refuseReadOnly(Nav&, bool always);
    void readLibrary(Nav&);  // readOnly_, as the library says now
    WorkerFactory makeWorker_;
    int flashEvery_;
    Lipc* lipc_;
    std::unique_ptr<RenderWorker> worker_;
    std::shared_ptr<const PageImage> image_;
    // Color shown (ColorCaps::on): pages rendered in color, highlights and the bar's dots in
    // Zotero's colours. Followed in pumpEvents: a change renders the pages again.
    bool colorOn_ = false;
    std::vector<HighlightBox> highlights_;
    std::vector<TocEntry> toc_;
    std::optional<UserError> error_;
    std::unique_ptr<ReaderMenus> menus_;
    Layout layout_;
    DocPosition position_;
    std::string chapter_;
    int page_ = -1, pageCount_ = 0, turns_ = 0;
    int views_ = 1;  // PDF column view: views per PDF page (the engine's pages are views)
    int64_t wordsLeft_ = 0;
    double progress_ = 0;
    bool turning_ = false;
    int turnTarget_ = -1;  // the page a turn (not a jump) is on its way to
    int64_t turnAskedMs_ = 0;  // when it was asked for (the log's turn times)
    std::function<void(uint64_t, const std::vector<SearchHit>&)> searchListener_;
    bool layoutPending_ = false;  // re-paginating: page numbers are about to change
    uint64_t layoutId_ = 0;       // the last setLayout's id: its pages end layoutPending_
    struct PendingGo {
        int page = 0, count = 0, views = 1;  // asked for, in the pages counted then
    };
    std::optional<PendingGo> pendingGo_;  // turnTo while re-paginating
    // Selection mode.
    bool selecting_ = false, selDragging_ = false, selReleased_ = false;  // the bar waits for the finger to lift
    Point selAnchor_;
    uint64_t selPending_ = 0;
    uint64_t selShown_ = 0;  // the newest select answer drawn
    Rect selTouched_;        // every line the selection has covered (repainted when it closes)
    std::optional<Selection> selection_;
    std::unique_ptr<AnnotationBar> bar_;
    std::vector<std::string> selTags_;  // the tags marked on a new selection's bar (kept for its Note)
    std::optional<TextField> note_;
    Rect noteBox_;
    std::string colour_ = "#ffd400";  // the colour used last
    std::unique_ptr<AnnotationEditor> editor_;
    // A plugin's selection action (More… on the bar): running ("Working…" on the bar), then its pop-up.
    std::unique_ptr<PluginResult> result_;
    void tickResult(Nav&);
    void dropSelection();  // selection and bar gone (no repaint); a first run still going is stopped
    std::optional<AnnotationRecord> openAt_;  // asked for before the book opened
    void markJumpOrigin();  // before a jump: where Back returns to
    void back(Nav&);
    void toggleBookmark(Nav&);
    void sendBookmarks();
    struct BackEntry {
        DocPosition pos;
        int page = 0;
    };
    std::vector<BackEntry> back_;
    const LinkBox* linkNear(Point) const;
    bool tapLink(Point, Nav&);
    void followLink(const LinkInfo&);
    std::vector<LinkBox> links_;
    std::optional<LinkInfo> linkPopup_;
    bool endPrompt_ = false;
    uint64_t linkId_ = 0;
    int turnsSinceJump_ = 0;
    static constexpr int kBackTurns = 3;  // pages read at the new place before Back goes
    std::vector<Bookmark> marks_;
    // Where the worker last placed each bookmark, by position (a stale Page event can't pair a
    // bookmark with another's page).
    std::vector<std::pair<std::string, int>> markPlaces_;
    int markPage(const std::string& position) const;  // -1: not placed (yet)
    bool bookmarkArriving_ = false;  // the corner tapped mid-turn: the page that arrives gets a bookmark
    bool arriving_ = false;  // a jump is landing: if it lands where it started, it needs no Back
    void answerPosition(bool go, Nav&);
    uint64_t placeId_ = 0;  // where Zotero's newer position falls (a Placed event)
    std::string placeAfterFirstPage_;  // Zotero's newer position, asked about once the book shows a page
    // Zotero's position the reader holds (not yet compared): its value, version and page.
    std::string remoteValue_;
    int64_t remoteVersion_ = 0;
    int remotePage_ = -1;
    bool unplaced_ = false;  // Zotero's position can't be placed here: reading on decides
    struct PositionQuestion {
        std::string text;
    };
    // A re-layout counts pages again: where Zotero's position falls is asked again once the new
    // pages show (placingAgain_: only remotePage_ and the question's text change, nothing is answered).
    void placeRemoteAgain();
    bool placingAgain_ = false;
    std::optional<PositionQuestion> question_;
    int twoColumnsSetting_ = -1;  // AppSettings::twoColumns
    bool fullscreenSetting_ = false;  // AppSettings::fullscreenReading
    bool hideFooterSetting_ = false;  // AppSettings::hideFooter
    // Areas & Zoom to area.
    bool areaArmed_ = false, zoomArmed_ = false, areaDrawing_ = false;
    bool areaPen_ = false;  // drawn with the pen (its side button, Mark area, or Zoom area)
    Point areaFrom_, areaTo_, areaDrawnTo_;
    int64_t areaLastDrawMs_ = 0;
    Point selLast_;
    Rect pageBox_;      // where the page is drawn (an area stays on it); empty: the whole page area
    PageView pageView_; // current PDF-to-screen transform for Zoom to area
    bool zoomResetPending_ = false;
    Rect areaRectFor(Point to) const;
    void flushAreaMove(Nav&);
    void applyZoom(float x0, float y0, float x1, float y1, Nav&);
    void zoomToScreenRect(Rect r, Nav&);
    void panZoom(Direction dir, Nav&);
    void clearZoomForNavigation();
    // Manual PDF margin trim editor.
    enum class TrimHandle { None, Left, Right, Top, Bottom, TopLeft, TopRight, BottomLeft, BottomRight, Move };
    bool trimEditing_ = false;
    bool trimWaitingPage_ = false;
    bool trimSuggestOnLand_ = false;
    Layout trimSavedLayout_;
    float trimX0_ = 0.06f, trimY0_ = 0.06f, trimX1_ = 0.94f, trimY1_ = 0.94f;
    float trimDrawnX0_ = 0.06f, trimDrawnY0_ = 0.06f, trimDrawnX1_ = 0.94f, trimDrawnY1_ = 0.94f;
    TrimHandle trimDrag_ = TrimHandle::None;
    Point trimDragStart_{};
    float trimDragX0_ = 0, trimDragY0_ = 0, trimDragX1_ = 0, trimDragY1_ = 0;
    int64_t trimLastDrawMs_ = 0;
    Rect trimPageRect() const;
    Rect trimBoxScreenRectFor(float x0, float y0, float x1, float y1) const;
    TrimHandle hitTestTrimHandle(Point p) const;
    void applyTrimDragDelta(Point cur);
    void beginTrimDrag(Point start, Point cur, Nav&);
    void moveTrimDrag(Point cur, Nav&);
    void flushTrimMove(Nav&);
    void endTrimDrag(Point cur, Nav&);
    void damageTrimTransition(Rect before, Rect now, Waveform w, Nav&);
    void drawTrimOverlay(cairo_t* cr) const;
    int64_t areaDownMs_ = 0;
    struct SentArea {
        int page = -1;
        Rect rect;
        std::string colour;  // what it is saved in
        uint64_t layoutId = 0;
    };
    std::map<uint64_t, SentArea> areaSent_;  // being placed by the worker
    struct SavedArea {
        std::string key;
        int page = -1;
        Rect rect;
        std::string colour;
    };
    std::vector<SavedArea> areaSaved_;  // saved; framed until the page comes back with it
    std::string newAreaKey_;                 // just made: its colour, picked on the bar, is the next one's
    // Sticky notes.
    bool noteArmed_ = false;
    struct NotePlace {
        int page = -1;
        Point at;
    };
    std::optional<NotePlace> notePlace_;  // tapped; its text is being typed in note_
    struct SentNote {
        std::string text, colour;
    };
    std::map<uint64_t, SentNote> noteSent_;  // being placed by the worker
    std::unique_ptr<NotePopup> notePopup_;
    bool notePicking_ = false;  // its + Tag picker is pushed: the pop-up is back with the tag after it
    // Handwriting.
    bool inkDown_ = false, erasing_ = false;
    bool eraserNear_ = false;  // the system's wet ink pauses: its own eraser would draw
    bool buttonHeld_ = false;  // the side button: the pen taps, no ink
    bool penSeen_ = false;
    PenAction penAction_ = PenAction::Write;
    PenAction penButtonAction_ = PenAction::Tap;
    std::string inkColour_ = "#000000";
    bool paletteOpen_ = false;
    bool undoShown_ = false;  // the footer shows Undo (repainted when that changes)
    struct UndoInk {
        std::string key;  // an ink annotation saved here
        int page = -1;
        uint64_t seq = 0;  // its strokes' SentInk::seq
    };
    std::vector<UndoInk> inkUndo_;
    uint64_t inkSeq_ = 0;
    bool penSelecting_ = false;     // a side-button stroke selecting (Highlight or Underline)
    bool fingerSelecting_ = false;  // a finger's long press selecting where the palm may be
    std::string selAutoKind_;       // non-empty ("highlight" or "underline"): saved immediately on lift
    void selectionDone(Nav&);        // the bar, or that highlight
    // Palm rejection on PDF pages taking handwriting (a hand settling to write lands before the
    // pen is near enough to be seen): a finger's tap turns the page only if the pen doesn't come
    // within kPalmTurnWaitMs, and neither tap nor swipe turns within kAfterPenMs of the pen.
    bool penOnKindle_ = false;  // a pen has been used on this Kindle (device setting)
    int64_t lastPenMs_ = -1;
    // A finger's tap held back for the palm check: the page turns it adds up to, Undos, the chip,
    // Back, a bookmark, a link, an annotation opened, or the menus.
    struct PalmTap {
        int delta = 0;
        int undos = 0;
        bool chip = false;
        bool scratch = false;
        bool goToPage = false;
        bool back = false;
        bool bookmark = false;
        bool menus = false;
        std::optional<Point> link;
        std::optional<Point> edit;
        Direction zoomPan = Direction::None;
        int64_t dueMs = 0;
    };
    std::optional<PalmTap> palmTap_;
    void holdForPalm(Nav&, const PalmTap&);
    void runPalmTap(Nav&);
    bool palmGuarded(const Gesture&) const;
    std::optional<uint32_t> inkRgb(const std::string& colour) const;  // nullopt: black
    int penWidth_ = 1;
    bool wantsSystemInk() const override;
    std::string shownAnnotations_;  // sendAnnotations: what the worker was last given
    bool inkFlushGaveUp_ = false;
    bool toldInkLost_ = false, toldAreaLost_ = false;  // what the close gave up on, said once per kind
    std::optional<Point> wipeFrom_;  // a stroke we ignored started here (wet ink may show it)
    std::vector<Point> inkStroke_, eraserPath_;
    std::vector<std::vector<StrokeVec2>> inkPending_;  // smoothed strokes, not yet sent
    struct SentInk {
        int page = -1;
        std::vector<std::vector<StrokeVec2>> paths;
        bool erased = false;  // a path was erased while it was being placed: place the rest again
        std::string colour = "#000000";
        uint64_t seq = 0;  // when it was written (inkSeq_): Undo takes the newest
        int widthPx = kInkWidthPx;
        uint64_t layoutId = 0;
    };
    std::map<uint64_t, SentInk> inkSent_;  // sent to the worker, being placed
    struct SavedInk {
        std::string key;  // the annotation it became
        int page = -1;
        std::vector<std::vector<StrokeVec2>> paths;
        std::string colour = "#000000";
        int widthPx = kInkWidthPx;
    };
    std::vector<SavedInk> inkSaved_;  // saved; drawn (and erasable) until the page comes back with it
    int64_t inkFirstMs_ = 0;          // the first pending stroke's start
    int inkPage_ = -1;
    int64_t inkLastMs_ = 0, inkDownMs_ = 0;

    // On-demand math scratchpad drawer (Scribbles.pdf).
    void maybePushScribbleOnClose(Nav&);
    std::unique_ptr<ScribbleDrawer> scribble_;
    bool scribblePinArmed_ = false;
    bool scribblePendingOpen_ = false;
    int scribblePendingPage_ = 0;
    std::string scribbleServerEmptyKey_;  // empty-md5 attachment confirmed 404 NotOnServer
    int scribbleSlice_ = 0;  // discrete vertical slice (like columnView) while drawer covers bottom of page
    std::string scribbleAttKey_;
    int scribblePageCount_ = 0;
    std::map<std::string, int> scribblePinPages_;  // annotationKey -> 1-based scribble page
    std::map<int, std::vector<std::string>> scribblePinsByPage_;  // scribble page -> PDF page labels
};

}  // namespace zk
