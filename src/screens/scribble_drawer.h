#pragma once
// On-demand bottom scratchpad drawer for the PDF reader (Scribbles.pdf).
//
// Occupies the bottom ~36% of the window (expandable to ~62%) with an ultra-lean single-strip
// icon-only toolbox: pager (‹ 1/3 › +), full drawing tools (Pen, Marker, Highlighter, Eraser,
// Colour/Thickness dot), Undo, Pin (reference on current PDF page), overflow menu (⋯: Paper grid,
// Clear, Delete page), Expand (↕), and Close (×).

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <cairo.h>

#include "core/geometry.h"
#include "docs/scribble_pdf.h"
#include "platform/input.h"
#include "screens/screen.h"
#include "ui/gesture.h"

namespace zk {

class ScribbleDrawer {
public:
    enum class Tool { Pen, Marker, Highlighter, Eraser };
    enum class Result { Open, Closed, RequestPin, RequestGoToPage };

    struct Callbacks {
        std::function<void(const ScribbleDoc&, bool dirty)> save;
        // Returns {pins pointing directly to page1Based, pins pointing to pages > page1Based}.
        std::function<std::pair<int, int>(int page1Based)> countPinRefs;
        // Called after deleting page `page1Based`; `adjustPins` = true if user chose to update sticky notes.
        std::function<void(int page1Based, bool adjustPins)> onPageDeleted;
        // Called when the user deletes the last remaining page (scratchpad is now empty and should be removed).
        std::function<void()> onDeletedAll;
        // Called when the user changes the page size in the drawer overflow menu (persist as default).
        std::function<void(ScribblePageSize)> onDefaultSizeChanged;
        // Called when the user changes the pen side-button tool in the overflow menu (persist on device).
        std::function<void(Tool)> onSideButtonChanged;
    };

    ScribbleDrawer(ScribbleDoc doc, Callbacks cb, bool color, bool allowFingerDraw = true,
                   ScribblePageSize defaultSize = ScribblePageSize::A4, Tool sideButtonTool = Tool::Eraser);
    void setAllowFingerDraw(bool allow) { allowFingerDraw_ = allow; }
    bool allowFingerDraw() const { return allowFingerDraw_; }
    Tool sideButtonTool() const { return sideButtonTool_; }
    void setSideButtonTool(Tool t) { sideButtonTool_ = t; }

    Rect rect() const;        // full drawer bounds
    Rect barRect() const;     // lean single icon bar at top of drawer
    Rect canvasRect() const;  // drawing canvas viewport below the bar
    Rect pageSheetRect() const;  // visible portion of the fixed-size page inside canvasRect()
    int pagePixelHeight() const;  // full fixed-size page drawable height in screen pixels
    int scrollY() const;          // clamped vertical scroll offset inside the current page
    int maxScrollY() const;       // maximum vertical scroll offset (0 if whole page fits)
    bool scrollBy(int deltaPx, Nav& nav);
    ScribblePageSize currentPageSize() const { return doc_.pages[page_].size; }

    // Toolbar icon hit targets (in window coordinates).
    Rect prevRect() const;
    Rect pageNumRect() const;
    Rect nextRect() const;
    Rect addPageRect() const;
    Rect penRect() const;
    Rect markerRect() const;
    Rect highlighterRect() const;
    Rect eraserRect() const;
    Rect colourRect() const;
    Rect undoRect() const;
    Rect pinRect() const;
    Rect moreRect() const;
    Rect expandRect() const;
    Rect closeRect() const;

    // Popover & modal geometry (empty when closed).
    Rect colourPopoverRect() const;
    Rect overflowMenuRect() const;
    Rect overflowRowRect(int i) const;
    Rect deleteModalRect() const;
    Rect deleteButtonRect(int index) const;

    int currentPage1Based() const { return page_ + 1; }
    int pageCount() const { return static_cast<int>(doc_.pages.size()); }
    bool hasContent() const {
        return doc_.pages.size() > 1 || (!doc_.pages.empty() && !doc_.pages[0].strokes.empty());
    }
    bool goToPage(int page1Based);
    bool expanded() const { return expanded_; }
    bool pinArmed() const { return pinArmed_; }
    void setPinArmed(bool on) { pinArmed_ = on; }
    bool hasModal() const { return deleteModalOpen_ || colourOpen_ || menuOpen_; }
    bool deleteModalOpen() const { return deleteModalOpen_; }
    bool wantsSystemInk() const;
    int systemInkWidthPx() const;
    Tool tool() const { return tool_; }
    const ScribbleDoc& doc() const { return doc_; }
    bool canUndo() const { return !doc_.pages[page_].strokes.empty(); }
    bool dragsAtOnceFrom(Point p) const;

    static constexpr int64_t kColorSettleMs = 600;
    static constexpr int64_t kSaveDebounceMs = 2500;

    void draw(cairo_t* cr, bool currentPagePinned, const std::string& pinSummary = {}) const;
    Result onGesture(const Gesture& g, Nav& nav);
    bool onPen(const PenEvent& p, Nav& nav);
    void onTick(Nav& nav);
    void flushPersist();
    void cancelStroke();

private:
    static constexpr int kBarH = 76;  // ~6.4 mm at 300 ppi (matches 26px lean prototype)

    ScribblePage& currentPage() { return doc_.pages[page_]; }
    const ScribblePage& currentPage() const { return doc_.pages[page_]; }
    ScribblePoint toNorm(Point p) const;
    ScribblePoint toNormVec(ScribbleVec2 p) const;
    Point toPx(ScribblePoint pt) const;
    ScribbleVec2 toPxVec(ScribblePoint pt) const;
    Rect scrollTrackRect() const;
    Rect strokeBounds(const ScribbleStroke& st) const;
    std::string activeColor(Tool t) const;
    std::string activeColor() const { return activeColor(tool_); }
    float activeLogicalWidth(Tool t) const;
    float activeLogicalWidth() const { return activeLogicalWidth(tool_); }
    int activeWidthPx(Tool t) const;
    int activeWidthPx() const { return activeWidthPx(tool_); }
    void closePopovers();
    void beginStroke(Point p, Nav& nav, Tool t, bool fromSideButton = false);
    void beginStroke(Point p, Nav& nav) { beginStroke(p, nav, tool_, false); }
    void extendStroke(Point p, Nav& nav);
    void endStroke(Nav& nav);
    void eraseAt(Point p, Nav& nav);
    bool finishDelete(bool adjustPins, Nav& nav);
    void persist(bool dirty);

    Rect colourSwatchRect(int i) const;
    Rect thicknessRect(int i) const;

    ScribbleDoc doc_;
    Callbacks cb_;
    bool color_ = false;
    bool allowFingerDraw_ = true;
    ScribblePageSize defaultSize_ = ScribblePageSize::A4;
    int page_ = 0;
    int scrollY_ = 0;
    bool expanded_ = false;
    bool pinArmed_ = false;
    Tool tool_ = Tool::Pen;
    Tool sideButtonTool_ = Tool::Eraser;
    Tool strokeTool_ = Tool::Pen;
    bool buttonStroke_ = false;
    std::string inkColor_ = "#000000";
    std::string hlColor_ = "#ffd400";
    int widthIdx_ = 1;  // 0 thin, 1 medium, 2 thick

    bool colourOpen_ = false;
    bool menuOpen_ = false;
    bool deleteModalOpen_ = false;
    int deleteOnThis_ = 0;
    int deleteAfter_ = 0;

    bool drawing_ = false;
    bool fingerDrawing_ = false;
    bool erasing_ = false;
    bool hasLastErase_ = false;
    Point lastErasePt_{};
    void queueSettleRect(Rect r, bool colored);
    void clearPendingSettle();
    std::vector<Point> livePts_;
    Rect activeStrokeDirty_{};
    std::vector<Rect> pendingSettleRects_;
    bool pendingSettleColored_ = false;
    int64_t lastStrokeEndMs_ = 0;
    bool dirtySave_ = false;
};

}  // namespace zk
