#include "screens/scribble_drawer.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>

#include "docs/document.h"
#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }

constexpr double kPi = 3.14159265358979323846;
constexpr float kWidthScales[3] = {0.75f, 1.0f, 1.45f};

struct PaletteEntry {
    const char* hex;
    const char* name;
};

constexpr PaletteEntry kInkPalette[] = {
    {"#000000", "Black"},  {"#2e5cb8", "Blue"},   {"#c83232", "Red"},
    {"#2a8a4b", "Green"},  {"#8844bb", "Purple"}, {"#d97706", "Orange"},
};
constexpr PaletteEntry kHlPalette[] = {
    {"#ffd400", "Yellow"}, {"#5fb236", "Green"},  {"#2ea8e5", "Blue"},
    {"#ff6666", "Red"},    {"#a28ae5", "Purple"}, {"#f19837", "Orange"},
};
constexpr int kPaletteCount = 6;

void setHexColor(cairo_t* cr, const std::string& hex, bool color, double alpha = 1.0) {
    if (!color) {
        const uint8_t g = hex == "#000000" ? kInk : shadeOf(hex);
        cairo_set_source_rgba(cr, g / 255.0, g / 255.0, g / 255.0, alpha);
        return;
    }
    const uint32_t c = hex == "#000000" ? 0x000000u : zoteroRgb(hex);
    unsigned int rv = (c >> 16) & 0xff, gv = (c >> 8) & 0xff, bv = c & 0xff;
    if (hex.size() == 7 && hex[0] == '#') {
        unsigned int raw = 0;
        if (std::sscanf(hex.c_str() + 1, "%06x", &raw) == 1) {
            rv = (raw >> 16) & 0xff;
            gv = (raw >> 8) & 0xff;
            bv = raw & 0xff;
        }
    }
    cairo_set_source_rgba(cr, rv / 255.0, gv / 255.0, bv / 255.0, alpha);
}

// Distance squared from point p to segment ab (used for eraser hit-testing).
double pointSegDistSq(Point p, Point a, Point b) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double len2 = dx * dx + dy * dy;
    if (len2 < 1e-6) return double(p.x - a.x) * (p.x - a.x) + double(p.y - a.y) * (p.y - a.y);
    const double t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.0, 1.0);
    const double px = a.x + t * dx, py = a.y + t * dy;
    return (p.x - px) * (p.x - px) + (p.y - py) * (p.y - py);
}

void drawActivePill(cairo_t* cr, Rect r, bool active) {
    if (!active) return;
    roundedRect(cr, r.x + 6, r.y + 8, r.w - 12, r.h - 16, 12);
    gray(cr, kInk);
    cairo_fill(cr);
}

void setHighlighterTint(cairo_t* cr, const std::string& hex, bool color) {
    if (!color) {
        constexpr double g = 216.0 / 255.0;
        cairo_set_source_rgb(cr, g, g, g);
        return;
    }
    const uint32_t c = zoteroRgb(hex);
    unsigned int rv = (c >> 16) & 0xff, gv = (c >> 8) & 0xff, bv = c & 0xff;
    if (hex.size() == 7 && hex[0] == '#') {
        unsigned int raw = 0;
        if (std::sscanf(hex.c_str() + 1, "%06x", &raw) == 1) {
            rv = (raw >> 16) & 0xff;
            gv = (raw >> 8) & 0xff;
            bv = raw & 0xff;
        }
    }
    // Mix 38% highlight hue with 62% white so CAIRO_OPERATOR_DARKEN is 100% idempotent
    // across overlapping live segments while keeping black ink underneath crisp black.
    constexpr double mix = 0.38;
    const double r = (rv * mix + 255.0 * (1.0 - mix)) / 255.0;
    const double g = (gv * mix + 255.0 * (1.0 - mix)) / 255.0;
    const double b = (bv * mix + 255.0 * (1.0 - mix)) / 255.0;
    cairo_set_source_rgb(cr, r, g, b);
}

void drawStrokeSmooth(cairo_t* cr, const std::vector<ScribbleVec2>& pts, ScribbleTool tool, const std::string& hex,
                      double widthPx, bool color) {
    if (pts.empty()) return;
    cairo_save(cr);
    const bool hl = tool == ScribbleTool::Highlighter;
    if (hl) {
        cairo_set_operator(cr, CAIRO_OPERATOR_DARKEN);
        setHighlighterTint(cr, hex, color);
    } else {
        setHexColor(cr, hex, color, 1.0);
    }
    cairo_set_line_width(cr, std::max(1.5, widthPx));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, pts[0].x, pts[0].y);
    if (pts.size() == 1) {
        cairo_line_to(cr, pts[0].x + 0.5, pts[0].y);
    } else {
        const auto segs = buildSmoothStrokePath(pts);
        for (const auto& seg : segs) {
            if (seg.line) cairo_line_to(cr, seg.end.x, seg.end.y);
            else cairo_curve_to(cr, seg.c1.x, seg.c1.y, seg.c2.x, seg.c2.y, seg.end.x, seg.end.y);
        }
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawStrokePolyline(cairo_t* cr, const std::vector<Point>& pts, ScribbleTool tool, const std::string& hex,
                        double widthPx, bool color) {
    if (pts.empty()) return;
    cairo_save(cr);
    const bool hl = tool == ScribbleTool::Highlighter;
    if (hl) {
        cairo_set_operator(cr, CAIRO_OPERATOR_DARKEN);
        setHighlighterTint(cr, hex, color);
    } else {
        setHexColor(cr, hex, color, 1.0);
    }
    cairo_set_line_width(cr, std::max(1.5, widthPx));
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, pts[0].x, pts[0].y);
    if (pts.size() == 1) {
        cairo_line_to(cr, pts[0].x + 0.5, pts[0].y);
    } else {
        for (size_t i = 1; i < pts.size(); ++i) cairo_line_to(cr, pts[i].x, pts[i].y);
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

// Minimal crisp 300-ppi vector icons for the 76px toolbar.
void drawPenIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx + 10, cy - 16);
    cairo_line_to(cr, cx + 16, cy - 10);
    cairo_line_to(cr, cx - 8, cy + 14);
    cairo_line_to(cr, cx - 17, cy + 17);
    cairo_line_to(cr, cx - 14, cy + 8);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, cx + 5, cy - 11);
    cairo_line_to(cr, cx + 11, cy - 5);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawMarkerIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx + 6, cy - 17);
    cairo_line_to(cr, cx + 17, cy - 6);
    cairo_line_to(cr, cx - 3, cy + 14);
    cairo_line_to(cr, cx - 14, cy + 3);
    cairo_close_path(cr);
    cairo_stroke(cr);
    // Bold filled chisel tip
    cairo_move_to(cr, cx - 14, cy + 3);
    cairo_line_to(cr, cx - 18, cy + 15);
    cairo_line_to(cr, cx - 15, cy + 18);
    cairo_line_to(cr, cx - 3, cy + 14);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

void drawHighlighterIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx + 4, cy - 16);
    cairo_line_to(cr, cx + 16, cy - 4);
    cairo_line_to(cr, cx - 1, cy + 13);
    cairo_line_to(cr, cx - 11, cy + 13);
    cairo_line_to(cr, cx - 13, cy + 11);
    cairo_line_to(cr, cx - 13, cy + 1);
    cairo_close_path(cr);
    cairo_stroke(cr);
    // Broad highlight underline bar
    cairo_set_line_width(cr, 5.0);
    cairo_move_to(cr, cx - 17, cy + 19);
    cairo_line_to(cr, cx + 17, cy + 19);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawEraserIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx + 2, cy - 15);
    cairo_line_to(cr, cx + 16, cy - 1);
    cairo_line_to(cr, cx, cy + 15);
    cairo_line_to(cr, cx - 11, cy + 15);
    cairo_line_to(cr, cx - 17, cy + 9);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - 7, cy - 6);
    cairo_line_to(cr, cx + 7, cy + 8);
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy + 15);
    cairo_line_to(cr, cx + 16, cy + 15);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawUndoIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    // Clean U-turn curved arrow pointing left at top-left.
    cairo_move_to(cr, cx - 12, cy - 5);
    cairo_line_to(cr, cx + 3, cy - 5);
    cairo_arc(cr, cx + 3, cy + 4, 9, -0.5 * kPi, 0.5 * kPi);
    cairo_line_to(cr, cx - 7, cy + 13);
    cairo_stroke(cr);
    // Arrowhead meeting the exact tip (cx - 12, cy - 5).
    cairo_move_to(cr, cx - 5, cy - 12);
    cairo_line_to(cr, cx - 13, cy - 5);
    cairo_line_to(cr, cx - 5, cy + 2);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawPinIcon(cairo_t* cr, Rect r, uint8_t shade, bool pinnedDot) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - 9, cy - 15);
    cairo_line_to(cr, cx + 9, cy - 15);
    cairo_line_to(cr, cx + 6, cy - 3);
    cairo_line_to(cr, cx + 13, cy + 4);
    cairo_line_to(cr, cx - 13, cy + 4);
    cairo_line_to(cr, cx - 6, cy - 3);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy + 4);
    cairo_line_to(cr, cx, cy + 17);
    cairo_stroke(cr);
    if (pinnedDot) {
        cairo_arc(cr, r.x + r.w - 16, r.y + 16, 5.5, 0, 2 * kPi);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

void drawExpandIcon(cairo_t* cr, Rect r, uint8_t shade) {
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    cairo_save(cr);
    gray(cr, shade);
    cairo_set_line_width(cr, 3.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx, cy - 14);
    cairo_line_to(cr, cx, cy + 14);
    cairo_move_to(cr, cx - 8, cy - 6);
    cairo_line_to(cr, cx, cy - 14);
    cairo_line_to(cr, cx + 8, cy - 6);
    cairo_move_to(cr, cx - 8, cy + 6);
    cairo_line_to(cr, cx, cy + 14);
    cairo_line_to(cr, cx + 8, cy + 6);
    cairo_stroke(cr);
    cairo_restore(cr);
}

}  // namespace

ScribbleDrawer::ScribbleDrawer(ScribbleDoc doc, Callbacks cb, bool color, bool allowFingerDraw,
                               ScribblePageSize defaultSize, Tool sideButtonTool)
    : doc_(std::move(doc)),
      cb_(std::move(cb)),
      color_(color),
      allowFingerDraw_(allowFingerDraw),
      defaultSize_(defaultSize),
      sideButtonTool_(sideButtonTool) {
    if (doc_.pages.empty()) doc_.pages.push_back({"sc-1", ScribbleGrid::Dots, {}, defaultSize_, 0});
    page_ = scribbleLastModifiedPageIndex(doc_);
    scrollY_ = 0;
}

Rect ScribbleDrawer::rect() const {
    const int h = std::max(340, H() * (expanded_ ? 62 : 36) / 100);
    return {0, H() - h, W(), h};
}

Rect ScribbleDrawer::barRect() const {
    const Rect r = rect();
    return {r.x, r.y, r.w, kBarH};
}

Rect ScribbleDrawer::canvasRect() const {
    const Rect r = rect();
    return {r.x, r.y + kBarH, r.w, std::max(1, r.h - kBarH)};
}

int ScribbleDrawer::pagePixelHeight() const {
    const Rect c = canvasRect();
    const ScribblePageDims dims = scribblePageDims(currentPage().size);
    return std::max(1, static_cast<int>(std::lround(c.w * dims.aspect())));
}

int ScribbleDrawer::maxScrollY() const { return std::max(0, pagePixelHeight() - canvasRect().h); }

int ScribbleDrawer::scrollY() const { return std::clamp(scrollY_, 0, maxScrollY()); }

Rect ScribbleDrawer::pageSheetRect() const {
    const Rect c = canvasRect();
    const int visH = std::clamp(pagePixelHeight() - scrollY(), 1, c.h);
    return {c.x, c.y, c.w, visH};
}

Rect ScribbleDrawer::scrollTrackRect() const {
    if (maxScrollY() <= 0) return {};
    const Rect c = canvasRect();
    const int w = 56;
    return {c.x + c.w - w, c.y, w, c.h};
}

bool ScribbleDrawer::scrollBy(int deltaPx, Nav& nav) {
    const int maxY = maxScrollY();
    if (maxY <= 0) return false;
    const int before = scrollY();
    const int next = std::clamp(before + deltaPx, 0, maxY);
    if (next == before) return false;
    scrollY_ = next;
    clearPendingSettle();
    nav.damage(canvasRect(), Waveform::Quality);
    return true;
}

// Compact proportional toolbar layout so both PW5 (1236 px) and Scribe (1860/1986 px) stay balanced.
Rect ScribbleDrawer::prevRect() const {
    const Rect b = barRect();
    return {b.x + 12, b.y, 68, b.h};
}
Rect ScribbleDrawer::pageNumRect() const {
    const Rect b = barRect();
    const Rect pr = prevRect();
    const Rect nr = nextRect();
    return {pr.x + pr.w, b.y, nr.x - (pr.x + pr.w), b.h};
}
Rect ScribbleDrawer::nextRect() const {
    const Rect b = barRect();
    return {prevRect().x + prevRect().w + 92, b.y, 68, b.h};
}
Rect ScribbleDrawer::addPageRect() const {
    const Rect b = barRect();
    return {nextRect().x + nextRect().w, b.y, 68, b.h};
}

// Center 5-tool cluster (Pen, Marker, Highlighter, Eraser, Colour dot)
namespace {
constexpr int kToolW = 76;
constexpr int kToolGap = 4;
int toolsStartX(int w) {
    const int total = 5 * kToolW + 4 * kToolGap;
    return (w - total) / 2;
}
}  // namespace

Rect ScribbleDrawer::penRect() const { return {toolsStartX(W()), barRect().y, kToolW, kBarH}; }
Rect ScribbleDrawer::markerRect() const { return {toolsStartX(W()) + (kToolW + kToolGap), barRect().y, kToolW, kBarH}; }
Rect ScribbleDrawer::highlighterRect() const {
    return {toolsStartX(W()) + 2 * (kToolW + kToolGap), barRect().y, kToolW, kBarH};
}
Rect ScribbleDrawer::eraserRect() const {
    return {toolsStartX(W()) + 3 * (kToolW + kToolGap), barRect().y, kToolW, kBarH};
}
Rect ScribbleDrawer::colourRect() const {
    return {toolsStartX(W()) + 4 * (kToolW + kToolGap), barRect().y, kToolW, kBarH};
}

// Right 5-icon cluster (Undo, Pin | ⋯, Expand, Close)
Rect ScribbleDrawer::closeRect() const { return {W() - 12 - 68, barRect().y, 68, kBarH}; }
Rect ScribbleDrawer::expandRect() const { return {closeRect().x - 68, barRect().y, 68, kBarH}; }
Rect ScribbleDrawer::moreRect() const { return {expandRect().x - 68, barRect().y, 68, kBarH}; }
Rect ScribbleDrawer::pinRect() const { return {moreRect().x - 16 - 72, barRect().y, 72, kBarH}; }
Rect ScribbleDrawer::undoRect() const { return {pinRect().x - 72, barRect().y, 72, kBarH}; }

Rect ScribbleDrawer::colourPopoverRect() const {
    if (!colourOpen_) return {};
    const int w = 600, h = 188;
    const Rect c = colourRect();
    const int x = std::clamp(c.x + c.w / 2 - w / 2, 24, W() - w - 24);
    return {x, barRect().y + kBarH + 8, w, h};
}

Rect ScribbleDrawer::colourSwatchRect(int i) const {
    const Rect p = colourPopoverRect();
    if (p.empty()) return {};
    const int cell = (p.w - 48) / kPaletteCount;
    return {p.x + 24 + i * cell, p.y + 18, cell, 76};
}

Rect ScribbleDrawer::thicknessRect(int i) const {
    const Rect p = colourPopoverRect();
    if (p.empty()) return {};
    return {p.x + p.w - 24 - (3 - i) * 84, p.y + 112, 76, 58};
}

Rect ScribbleDrawer::overflowMenuRect() const {
    if (!menuOpen_) return {};
    const int w = 430, h = 416;
    const int y = std::min(barRect().y + kBarH + 8, std::max(0, H() - h - 8));
    return {W() - 24 - w, y, w, h};
}

Rect ScribbleDrawer::overflowRowRect(int i) const {
    const Rect m = overflowMenuRect();
    if (m.empty()) return {};
    // Top strip is the quiet info header (56 px); interactive rows 0..4 sit under it.
    return {m.x + 12, m.y + 64 + i * 68, m.w - 24, 64};
}

Rect ScribbleDrawer::deleteModalRect() const {
    if (!deleteModalOpen_) return {};
    const bool hasRefs = deleteOnThis_ > 0 || deleteAfter_ > 0;
    const int w = std::min(W() - 120, 820);
    const int h = hasRefs ? 510 : 390;
    return {(W() - w) / 2, (H() - h) / 2, w, h};
}

Rect ScribbleDrawer::deleteButtonRect(int index) const {
    const Rect m = deleteModalRect();
    if (m.empty()) return {};
    const bool hasRefs = deleteOnThis_ > 0 || deleteAfter_ > 0;
    const int count = hasRefs ? 3 : 2;
    if (index < 0 || index >= count) return {};
    const int btnH = 80, gap = 16;
    const int top = m.y + m.h - 32 - count * btnH - (count - 1) * gap;
    return {m.x + 36, top + index * (btnH + gap), m.w - 72, btnH};
}

bool ScribbleDrawer::goToPage(int page1Based) {
    if (page1Based < 1 || page1Based > static_cast<int>(doc_.pages.size())) return false;
    flushPersist();
    clearPendingSettle();
    page_ = page1Based - 1;
    scrollY_ = 0;
    closePopovers();
    return true;
}

bool ScribbleDrawer::wantsSystemInk() const {
    return !pinArmed_ && !hasModal() && (tool_ == Tool::Pen || tool_ == Tool::Marker);
}

int ScribbleDrawer::systemInkWidthPx() const { return activeWidthPx(); }

bool ScribbleDrawer::dragsAtOnceFrom(Point p) const {
    if (!allowFingerDraw_ || pinArmed_ || hasModal() || !pageSheetRect().contains(p)) return false;
    // Leave the thin right-edge scroll track free for Swipe Up/Down on finger-only devices.
    if (maxScrollY() > 0 && scrollTrackRect().contains(p)) return false;
    return true;
}

ScribblePoint ScribbleDrawer::toNorm(Point p) const {
    return toNormVec({static_cast<double>(p.x), static_cast<double>(p.y)});
}

ScribblePoint ScribbleDrawer::toNormVec(ScribbleVec2 p) const {
    const Rect c = canvasRect();
    const int ph = pagePixelHeight();
    const int sy = scrollY();
    const float nx = std::clamp(static_cast<float>((p.x - c.x) / std::max(1, c.w)), 0.0f, 1.0f);
    const float ny = std::clamp(static_cast<float>((p.y - c.y + sy) / std::max(1, ph)), 0.0f, 1.0f);
    return {nx, ny};
}

ScribbleVec2 ScribbleDrawer::toPxVec(ScribblePoint pt) const {
    const Rect c = canvasRect();
    const int ph = pagePixelHeight();
    const int sy = scrollY();
    return {c.x + static_cast<double>(pt.x) * c.w, c.y + static_cast<double>(pt.y) * ph - sy};
}

Point ScribbleDrawer::toPx(ScribblePoint pt) const {
    const ScribbleVec2 v = toPxVec(pt);
    return {static_cast<int>(std::lround(v.x)), static_cast<int>(std::lround(v.y))};
}

Rect ScribbleDrawer::strokeBounds(const ScribbleStroke& st) const {
    if (st.pts.empty()) return {};
    const Rect c = canvasRect();
    int minX = INT_MAX, minY = INT_MAX, maxX = INT_MIN, maxY = INT_MIN;
    for (const auto& pt : st.pts) {
        const Point px = toPx(pt);
        minX = std::min(minX, px.x);
        minY = std::min(minY, px.y);
        maxX = std::max(maxX, px.x);
        maxY = std::max(maxY, px.y);
    }
    const int pad = std::max(6, static_cast<int>(std::ceil(static_cast<double>(st.width) * c.w / 1000.0))) + 8;
    return Rect{minX - pad, minY - pad, (maxX - minX) + 2 * pad + 1, (maxY - minY) + 2 * pad + 1}.intersected(c);
}

std::string ScribbleDrawer::activeColor(Tool t) const { return t == Tool::Highlighter ? hlColor_ : inkColor_; }

float ScribbleDrawer::activeLogicalWidth(Tool t) const {
    const float base = t == Tool::Highlighter ? 24.0f : t == Tool::Marker ? 6.0f : 2.8f;
    return base * kWidthScales[std::clamp(widthIdx_, 0, 2)];
}

int ScribbleDrawer::activeWidthPx(Tool t) const {
    const Rect c = canvasRect();
    return std::max(2, static_cast<int>(std::lround(activeLogicalWidth(t) * c.w / 1000.0)));
}

void ScribbleDrawer::closePopovers() {
    colourOpen_ = false;
    menuOpen_ = false;
}

void ScribbleDrawer::persist(bool dirty) {
    dirtySave_ = false;
    if (cb_.save) cb_.save(doc_, dirty);
}

void ScribbleDrawer::flushPersist() {
    if (!dirtySave_) return;
    persist(true);
}

void ScribbleDrawer::cancelStroke() {
    drawing_ = false;
    buttonStroke_ = false;
    fingerDrawing_ = false;
    erasing_ = false;
    hasLastErase_ = false;
    livePts_.clear();
    activeStrokeDirty_ = {};
}

void ScribbleDrawer::queueSettleRect(Rect r, bool colored) {
    r = r.intersected(canvasRect());
    if (r.empty()) return;
    pendingSettleColored_ = pendingSettleColored_ || colored;
    // Merge into an existing rect if overlapping or within 48 px, avoiding giant full-canvas unions
    // when two strokes are drawn in opposite corners of the page.
    constexpr int kMergePad = 48;
    for (Rect& existing : pendingSettleRects_) {
        const Rect grown{existing.x - kMergePad, existing.y - kMergePad, existing.w + 2 * kMergePad,
                         existing.h + 2 * kMergePad};
        if (!grown.intersected(r).empty()) {
            existing = existing.united(r);
            return;
        }
    }
    if (pendingSettleRects_.size() < 6) {
        pendingSettleRects_.push_back(r);
    } else {
        pendingSettleRects_.back() = pendingSettleRects_.back().united(r);
    }
}

void ScribbleDrawer::clearPendingSettle() {
    pendingSettleRects_.clear();
    pendingSettleColored_ = false;
}

void ScribbleDrawer::onTick(Nav& nav) {
    if (drawing_ || erasing_) return;
    const int64_t now = nav.nowMs();
    if (!pendingSettleRects_.empty()) {
        if (now - lastStrokeEndMs_ >= kColorSettleMs) {
            const Rect r = pendingSettleRects_.front();
            pendingSettleRects_.erase(pendingSettleRects_.begin());
            const bool colored = pendingSettleColored_;
            if (pendingSettleRects_.empty()) pendingSettleColored_ = false;
            else nav.wakeAt(now);
            nav.damage(r, colored ? Waveform::Quality : Waveform::Ui);
        } else {
            nav.wakeAt(lastStrokeEndMs_ + kColorSettleMs);
        }
    }
    if (dirtySave_) {
        if (now - lastStrokeEndMs_ >= kSaveDebounceMs) {
            flushPersist();
        } else {
            nav.wakeAt(lastStrokeEndMs_ + kSaveDebounceMs);
        }
    }
}

void ScribbleDrawer::draw(cairo_t* cr, bool currentPagePinned, const std::string& pinSummary) const {
    const Rect r = rect();
    const Rect b = barRect();
    const Rect c = canvasRect();

    double clipX0 = 0, clipY0 = 0, clipX1 = W(), clipY1 = H();
    cairo_clip_extents(cr, &clipX0, &clipY0, &clipX1, &clipY1);
    const bool drawBar = clipY0 < b.y + b.h;
    const bool drawCanvas = clipY1 > c.y;

    // Drawer background + crisp top rule
    if (drawBar) {
        fillRect(cr, b, kPaper);
        fillRect(cr, {r.x, r.y, r.w, 4}, kInk);
        fillRect(cr, {b.x, b.y + b.h - 2, b.w, 2}, kRule);

        // Left: pager ‹ 1/3 › + (tap page counter to jump by number when > 1 page)
        const bool hasPrev = page_ > 0;
        const bool hasNext = page_ + 1 < static_cast<int>(doc_.pages.size());
        centredText(cr, "‹", {kSans, 10, 500, false, hasPrev ? kInk : kRule}, prevRect());
        const Rect numRect = pageNumRect();
        centredText(cr, std::to_string(page_ + 1) + "/" + std::to_string(doc_.pages.size()), {kSans, 7.5, 700, false, kInk}, numRect);
        if (doc_.pages.size() > 1) {
            fillRect(cr, {numRect.x + 18, numRect.y + numRect.h - 14, numRect.w - 36, 2}, kSecondary);
        }
        centredText(cr, "›", {kSans, 10, 500, false, hasNext ? kInk : kRule}, nextRect());
        centredText(cr, "+", {kSans, 9.5, 500, false, kInk}, addPageRect());

        // Center: Pen, Marker, Highlighter, Eraser, Colour swatch
        drawActivePill(cr, penRect(), tool_ == Tool::Pen);
        drawPenIcon(cr, penRect(), tool_ == Tool::Pen ? 255 : kInk);

        drawActivePill(cr, markerRect(), tool_ == Tool::Marker);
        drawMarkerIcon(cr, markerRect(), tool_ == Tool::Marker ? 255 : kInk);

        drawActivePill(cr, highlighterRect(), tool_ == Tool::Highlighter);
        drawHighlighterIcon(cr, highlighterRect(), tool_ == Tool::Highlighter ? 255 : kInk);

        drawActivePill(cr, eraserRect(), tool_ == Tool::Eraser);
        drawEraserIcon(cr, eraserRect(), tool_ == Tool::Eraser ? 255 : kInk);

        {
            const Rect crct = colourRect();
            drawActivePill(cr, crct, colourOpen_);
            const double cx = crct.x + crct.w / 2.0, cy = crct.y + crct.h / 2.0;
            cairo_save(cr);
            setHexColor(cr, activeColor(), color_, tool_ == Tool::Eraser ? 0.35 : 1.0);
            cairo_arc(cr, cx, cy, 17, 0, 2 * kPi);
            cairo_fill_preserve(cr);
            gray(cr, colourOpen_ ? 255 : kSecondary);
            cairo_set_line_width(cr, 2.5);
            cairo_stroke(cr);
            cairo_restore(cr);
        }

        // Right: Undo, Pin | ⋯, Expand, Close
        drawUndoIcon(cr, undoRect(), canUndo() ? kInk : kRule);

        drawActivePill(cr, pinRect(), pinArmed_);
        drawPinIcon(cr, pinRect(), pinArmed_ ? 255 : kInk, currentPagePinned && !pinArmed_);

        // Subtle divider between Pin and ⋯
        fillRect(cr, {moreRect().x - 9, b.y + 20, 2, b.h - 40}, kRule);

        drawActivePill(cr, moreRect(), menuOpen_);
        centredText(cr, "···", {kSans, 8.5, 700, false, menuOpen_ ? uint8_t{255} : kInk}, moreRect());

        drawExpandIcon(cr, expandRect(), kInk);
        centredText(cr, "×", {kSans, 10.5, 400, false, kInk}, closeRect());
    }

    const ScribblePage& pg = currentPage();
    // Canvas background grid + vector strokes (clipped to dirty rect for snappy partial redraws)
    if (drawCanvas) {
        cairo_save(cr);
        cairo_rectangle(cr, c.x, c.y, c.w, c.h);
        cairo_clip(cr);

        double cx0 = c.x, cy0 = c.y, cx1 = c.x + c.w, cy1 = c.y + c.h;
        cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
        const Rect sheet = pageSheetRect();
        const int sy = scrollY();
        const int ph = pagePixelHeight();
        const ScribblePageDims dims = scribblePageDims(pg.size);

        // Fill visible page sheet white; if a short legacy page ends before the bottom of the
        // expanded drawer, draw a subtle gray backdrop below it instead of stretching the page.
        fillRect(cr,
                 Rect{static_cast<int>(std::floor(cx0)), static_cast<int>(std::floor(cy0)),
                      std::max(1, static_cast<int>(std::ceil(cx1 - cx0))),
                      std::max(1, static_cast<int>(std::ceil(cy1 - cy0)))}
                     .intersected(sheet),
                 255);
        if (sheet.y + sheet.h < c.y + c.h) {
            fillRect(cr, {c.x, sheet.y + sheet.h, c.w, 2}, kRule);
            fillRect(cr, {c.x, sheet.y + sheet.h + 2, c.w, std::max(0, (c.y + c.h) - (sheet.y + sheet.h + 2))}, 238);
        }

        // Clip grid and ink strictly to the visible page sheet.
        cairo_save(cr);
        cairo_rectangle(cr, sheet.x, sheet.y, sheet.w, sheet.h);
        cairo_clip(cr);

        const double ptToPx = static_cast<double>(c.w) / dims.widthPt;
        if (pg.grid == ScribbleGrid::Dots) {
            gray(cr, 200);
            const double stepPx = std::max(18.0, dims.dotStepPt * ptToPx);
            const double xMargin = stepPx;
            const double xMax = c.x + c.w - 14.0 * ptToPx;
            const double yMaxPage = ph - 14.0 * ptToPx;
            const int kx0 = std::max(1, static_cast<int>(std::floor((cx0 - 4.0 - c.x) / stepPx)));
            const int ky0 = std::max(1, static_cast<int>(std::floor((cy0 - 4.0 - c.y + sy) / stepPx)));
            for (int ky = ky0;; ++ky) {
                const double yp = ky * stepPx;
                if (yp > yMaxPage) break;
                const double ys = c.y + yp - sy;
                if (ys > cy1 + 4.0) break;
                if (ys < cy0 - 4.0) continue;
                for (int kx = kx0;; ++kx) {
                    const double xs = c.x + kx * stepPx;
                    if (xs > xMax || xs > cx1 + 4.0) break;
                    if (xs < c.x + xMargin - 0.5 || xs < cx0 - 4.0) continue;
                    cairo_rectangle(cr, xs - 2.0, ys - 2.0, 4.0, 4.0);
                }
            }
            cairo_fill(cr);
        } else if (pg.grid == ScribbleGrid::Ruled) {
            gray(cr, 222);
            cairo_set_line_width(cr, 1.5);
            const double stepPx = std::max(24.0, dims.ruleStepPt * ptToPx);
            const double yMaxPage = ph - 16.0 * ptToPx;
            const double x0 = c.x + 16.0 * ptToPx;
            const double x1 = c.x + c.w - 16.0 * ptToPx;
            const int ky0 = std::max(1, static_cast<int>(std::floor((cy0 - 4.0 - c.y + sy) / stepPx)));
            for (int ky = ky0;; ++ky) {
                const double yp = ky * stepPx;
                if (yp > yMaxPage) break;
                const double ys = c.y + yp - sy;
                if (ys > cy1 + 4.0) break;
                if (ys < cy0 - 4.0) continue;
                cairo_move_to(cr, x0, ys);
                cairo_line_to(cr, x1, ys);
            }
            cairo_stroke(cr);
        }

        const Rect clipR{static_cast<int>(std::floor(cx0)), static_cast<int>(std::floor(cy0)),
                         std::max(1, static_cast<int>(std::ceil(cx1 - cx0))),
                         std::max(1, static_cast<int>(std::ceil(cy1 - cy0)))};
        auto drawSaved = [&](bool highlighters) {
            for (const auto& st : pg.strokes) {
                if ((st.tool == ScribbleTool::Highlighter) != highlighters) continue;
                if (st.pts.empty()) continue;
                const double wPx = std::max(1.5, static_cast<double>(st.width) * c.w / 1000.0);
                const int pad = static_cast<int>(std::ceil(wPx / 2.0)) + 4;
                double minX = 1e9, minY = 1e9, maxX = -1e9, maxY = -1e9;
                std::vector<ScribbleVec2> pts;
                pts.reserve(st.pts.size());
                for (const auto& pt : st.pts) {
                    const ScribbleVec2 px = toPxVec(pt);
                    minX = std::min(minX, px.x);
                    minY = std::min(minY, px.y);
                    maxX = std::max(maxX, px.x);
                    maxY = std::max(maxY, px.y);
                    pts.push_back(px);
                }
                if (maxX + pad < clipR.x || minX - pad > clipR.x + clipR.w || maxY + pad < clipR.y ||
                    minY - pad > clipR.y + clipR.h)
                    continue;
                drawStrokeSmooth(cr, pts, st.tool, st.color, wPx, color_);
            }
        };
        drawSaved(true);
        drawSaved(false);
        if (drawing_ && !livePts_.empty()) {
            const ScribbleTool t = strokeTool_ == Tool::Highlighter ? ScribbleTool::Highlighter
                                   : strokeTool_ == Tool::Marker    ? ScribbleTool::Marker
                                                                    : ScribbleTool::Pen;
            drawStrokePolyline(cr, livePts_, t, activeColor(strokeTool_), activeWidthPx(strokeTool_), color_);
        }
        cairo_restore(cr);

        // Subtle vertical page-scroll indicator on the right edge whenever the fixed page is taller than the drawer.
        if (const int maxY = maxScrollY(); maxY > 0 && cx1 >= c.x + c.w - 22) {
            const int trackTop = c.y + 16;
            const int trackH = std::max(40, c.h - 32);
            const int thumbH = std::clamp(trackH * c.h / std::max(1, ph), 36, trackH);
            const int thumbY = trackTop + (trackH - thumbH) * sy / maxY;
            const int barX = c.x + c.w - 14;
            roundedRect(cr, barX, trackTop, 6, trackH, 3);
            gray(cr, 232);
            cairo_fill(cr);
            roundedRect(cr, barX, thumbY, 6, thumbH, 3);
            gray(cr, kSecondary);
            cairo_fill(cr);
        }
        cairo_restore(cr);
    }

    // Colour & Thickness popover
    if (colourOpen_) {
        const Rect p = colourPopoverRect();
        roundedRect(cr, p.x + 1.5, p.y + 1.5, p.w - 3, p.h - 3, 18);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        const auto* pal = tool_ == Tool::Highlighter ? kHlPalette : kInkPalette;
        const std::string cur = activeColor();
        for (int i = 0; i < kPaletteCount; ++i) {
            const Rect sw = colourSwatchRect(i);
            const double cx = sw.x + sw.w / 2.0, cy = sw.y + sw.h / 2.0;
            cairo_save(cr);
            setHexColor(cr, pal[i].hex, color_);
            cairo_arc(cr, cx, cy, 24, 0, 2 * kPi);
            cairo_fill_preserve(cr);
            gray(cr, 120);
            cairo_set_line_width(cr, 2);
            cairo_stroke(cr);
            if (cur == pal[i].hex) {
                gray(cr, kInk);
                cairo_set_line_width(cr, 4.5);
                cairo_arc(cr, cx, cy, 32, 0, 2 * kPi);
                cairo_stroke(cr);
            }
            cairo_restore(cr);
        }
        fillRect(cr, {p.x + 24, p.y + 102, p.w - 48, 2}, kRule);
        centredText(cr, "Thickness", {kSans, 7, 500, false, kSecondary}, {p.x + 24, p.y + 112, 200, 58}, Align::Left);
        constexpr double kBarW[3] = {3.0, 6.5, 11.0};
        for (int i = 0; i < 3; ++i) {
            const Rect tr = thicknessRect(i);
            drawActivePill(cr, tr, widthIdx_ == i);
            cairo_save(cr);
            gray(cr, widthIdx_ == i ? 255 : kInk);
            cairo_set_line_width(cr, kBarW[i]);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_move_to(cr, tr.x + 20, tr.y + tr.h / 2.0);
            cairo_line_to(cr, tr.x + tr.w - 20, tr.y + tr.h / 2.0);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
    }

    // Overflow popover (⋯)
    if (menuOpen_) {
        const Rect m = overflowMenuRect();
        roundedRect(cr, m.x + 1.5, m.y + 1.5, m.w - 3, m.h - 3, 18);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);

        const std::string refLine = pinSummary.empty() ? "Not pinned to paper yet" : pinSummary;
        centredText(cr, refLine, {kSans, 6.5, 400, false, kSecondary}, {m.x + 24, m.y + 12, m.w - 48, 44}, Align::Left);
        fillRect(cr, {m.x + 16, m.y + 58, m.w - 32, 2}, kRule);

        const char* gLabel = pg.grid == ScribbleGrid::Dots ? "Dots" : pg.grid == ScribbleGrid::Ruled ? "Ruled" : "Blank";
        const Rect r0 = overflowRowRect(0);
        centredText(cr, "Paper", {kSans, 7.5, 400, false, kInk}, {r0.x + 12, r0.y, r0.w / 2, r0.h}, Align::Left);
        centredText(cr, gLabel, {kSans, 7.5, 500, false, kSecondary}, {r0.x + r0.w / 2, r0.y, r0.w / 2 - 12, r0.h}, Align::Right);

        const Rect r1 = overflowRowRect(1);
        centredText(cr, "Page size", {kSans, 7.5, 400, false, kInk}, {r1.x + 12, r1.y, r1.w / 2, r1.h}, Align::Left);
        centredText(cr, scribblePageSizeLabel(pg.size), {kSans, 7.5, 500, false, kSecondary},
                    {r1.x + r1.w / 2, r1.y, r1.w / 2 - 12, r1.h}, Align::Right);

        const char* sbLabel = sideButtonTool_ == Tool::Eraser        ? "Eraser"
                            : sideButtonTool_ == Tool::Highlighter   ? "Highlighter"
                            : sideButtonTool_ == Tool::Marker        ? "Marker"
                                                                     : "Pen";
        const Rect r2 = overflowRowRect(2);
        centredText(cr, "Side button", {kSans, 7.5, 400, false, kInk}, {r2.x + 12, r2.y, r2.w / 2, r2.h}, Align::Left);
        centredText(cr, sbLabel, {kSans, 7.5, 500, false, kSecondary},
                    {r2.x + r2.w / 2, r2.y, r2.w / 2 - 12, r2.h}, Align::Right);

        const Rect r3 = overflowRowRect(3);
        centredText(cr, "Clear page", {kSans, 7.5, 400, false, kInk}, {r3.x + 12, r3.y, r3.w - 24, r3.h}, Align::Left);

        fillRect(cr, {m.x + 16, r3.y + r3.h + 1, m.w - 32, 2}, kRule);
        const Rect r4 = overflowRowRect(4);
        centredText(cr, "Delete page…", {kSans, 7.5, 700, false, kInk}, {r4.x + 12, r4.y, r4.w - 24, r4.h}, Align::Left);
    }

    // Delete-page confirmation dialog
    if (deleteModalOpen_) {
        const Rect m = deleteModalRect();
        roundedRect(cr, m.x + 2, m.y + 2, m.w - 4, m.h - 4, 20);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 4);
        cairo_stroke(cr);

        const int pNum = page_ + 1;
        drawText(cr, "Delete page " + std::to_string(pNum) + " of Scribbles.pdf?", {kSans, 9, 700},
                 {m.x + 36, m.y + 32, m.w - 72, 56}, 1);
        const bool hasRefs = deleteOnThis_ > 0 || deleteAfter_ > 0;
        std::string body;
        if (!hasRefs) {
            body = "No sticky notes on this paper reference page " + std::to_string(pNum) + " or later.";
        } else {
            if (deleteOnThis_ > 0)
                body += std::to_string(deleteOnThis_) + (deleteOnThis_ == 1 ? " pin points" : " pins point") + " to page " +
                        std::to_string(pNum);
            if (deleteOnThis_ > 0 && deleteAfter_ > 0) body += ", and ";
            if (deleteAfter_ > 0)
                body += std::to_string(deleteAfter_) + (deleteAfter_ == 1 ? " pin points" : " pins point") + " to later pages";
            body += ". Update page numbers in existing sticky notes?";
        }
        drawText(cr, body, {kSerif, 8, 400, false, kSecondary}, {m.x + 36, m.y + 98, m.w - 72, 120}, 3);

        if (hasRefs) {
            drawButton(cr, deleteButtonRect(0), "Delete & update sticky notes", true);
            drawButton(cr, deleteButtonRect(1), "Delete page only", false);
            drawButton(cr, deleteButtonRect(2), "Cancel", false);
        } else {
            drawButton(cr, deleteButtonRect(0), "Delete page", true);
            drawButton(cr, deleteButtonRect(1), "Cancel", false);
        }
    }
}

void ScribbleDrawer::beginStroke(Point p, Nav& nav, Tool t, bool fromSideButton) {
    drawing_ = true;
    strokeTool_ = t;
    buttonStroke_ = fromSideButton;
    livePts_ = {p};
    const int w = activeWidthPx(strokeTool_);
    const int pad = (w + 1) / 2 + 2;
    const Rect dirty = Rect{p.x - pad, p.y - pad, 2 * pad + 1, 2 * pad + 1}.intersected(canvasRect());
    activeStrokeDirty_ = dirty;
    // Hardware wet ink is paused by ReaderScreen while the side button is held, so draw live via
    // paintNow whenever fromSideButton is true (as well as for Highlighter or non-wet-ink devices).
    if (!nav.systemInk() || buttonStroke_ || strokeTool_ == Tool::Highlighter) {
        const ScribbleTool st = strokeTool_ == Tool::Highlighter ? ScribbleTool::Highlighter
                              : strokeTool_ == Tool::Marker      ? ScribbleTool::Marker
                                                                 : ScribbleTool::Pen;
        const Waveform wf = strokeTool_ == Tool::Highlighter ? Waveform::Highlight : Waveform::Ink;
        nav.paintNow(dirty, wf,
                     [&](cairo_t* cr) { drawStrokePolyline(cr, {p}, st, activeColor(strokeTool_), w, color_); });
    }
}

void ScribbleDrawer::extendStroke(Point p, Nav& nav) {
    if (!drawing_ || livePts_.empty()) return;
    const Point prev = livePts_.back();
    if (p == prev) return;
    livePts_.push_back(p);
    const int w = activeWidthPx(strokeTool_);
    const int pad = (w + 1) / 2 + 2;
    const Rect dirty = Rect{std::min(prev.x, p.x) - pad, std::min(prev.y, p.y) - pad,
                            std::abs(p.x - prev.x) + 2 * pad + 1, std::abs(p.y - prev.y) + 2 * pad + 1}
                           .intersected(canvasRect());
    activeStrokeDirty_ = activeStrokeDirty_.united(dirty);
    if (!nav.systemInk() || buttonStroke_ || strokeTool_ == Tool::Highlighter) {
        const ScribbleTool st = strokeTool_ == Tool::Highlighter ? ScribbleTool::Highlighter
                              : strokeTool_ == Tool::Marker      ? ScribbleTool::Marker
                                                                 : ScribbleTool::Pen;
        const Waveform wf = strokeTool_ == Tool::Highlighter ? Waveform::Highlight : Waveform::Ink;
        nav.paintNow(dirty, wf, [&](cairo_t* cr) {
            drawStrokePolyline(cr, {prev, p}, st, activeColor(strokeTool_), w, color_);
        });
    }
}

void ScribbleDrawer::endStroke(Nav& nav) {
    if (!drawing_) return;
    drawing_ = false;
    const bool wasButton = buttonStroke_;
    buttonStroke_ = false;
    if (!livePts_.empty()) {
        const bool wasEmpty = currentPage().strokes.empty();
        std::vector<ScribbleVec2> raw;
        raw.reserve(livePts_.size());
        for (const Point& pt : livePts_) raw.push_back({static_cast<double>(pt.x), static_cast<double>(pt.y)});
        const auto smoothed = smoothStrokePoints(raw, 0.45);
        ScribbleStroke st;
        st.tool = strokeTool_ == Tool::Highlighter ? ScribbleTool::Highlighter
                : strokeTool_ == Tool::Marker      ? ScribbleTool::Marker
                                                   : ScribbleTool::Pen;
        st.color = activeColor(strokeTool_);
        st.width = activeLogicalWidth(strokeTool_);
        st.pts.reserve(smoothed.size());
        for (const ScribbleVec2& pt : smoothed) st.pts.push_back(toNormVec(pt));
        const bool coloredSettle = st.tool == ScribbleTool::Highlighter ||
                                   (st.color != "#000000" && (color_ || nav.systemInk()));
        const bool anySettle = coloredSettle || !nav.systemInk() || wasButton;
        currentPage().strokes.push_back(std::move(st));
        currentPage().modifiedMs = nav.nowMs();
        livePts_.clear();

        // Debounce disk/SQLite persistence so rapid strokes never stall on pen lift.
        dirtySave_ = true;
        lastStrokeEndMs_ = nav.nowMs();
        nav.wakeAt(lastStrokeEndMs_ + kSaveDebounceMs);

        // Only light up the B&W Undo icon on the very first stroke (never repaint the whole
        // barRect/swatch dot or canvasRect on every pen lift!).
        if (wasEmpty) nav.damage(undoRect(), Waveform::Ui);

        // Defer a single non-flashing settle of ONLY the stroke bounding box until 600 ms after
        // the user pauses writing: clears any WFM_A2 dot-grid/edge artefacts for black ink (GL16)
        // and brings out full Kaleido 3 color for colored ink & highlighters (GCC16).
        if (anySettle && !activeStrokeDirty_.empty()) {
            const Rect padded{activeStrokeDirty_.x - 6, activeStrokeDirty_.y - 6, activeStrokeDirty_.w + 12,
                              activeStrokeDirty_.h + 12};
            queueSettleRect(padded, coloredSettle);
            nav.wakeAt(lastStrokeEndMs_ + kColorSettleMs);
        }
        activeStrokeDirty_ = {};
    }
}

void ScribbleDrawer::eraseAt(Point p, Nav& nav) {
    std::vector<Point> samples;
    if (erasing_ && hasLastErase_) {
        const double dx = p.x - lastErasePt_.x;
        const double dy = p.y - lastErasePt_.y;
        const double dist = std::hypot(dx, dy);
        const int steps = std::max(1, static_cast<int>(std::ceil(dist / 8.0)));
        samples.reserve(static_cast<size_t>(steps));
        for (int s = 1; s <= steps; ++s) {
            const double t = static_cast<double>(s) / steps;
            samples.push_back({static_cast<int>(std::lround(lastErasePt_.x + dx * t)),
                               static_cast<int>(std::lround(lastErasePt_.y + dy * t))});
        }
    } else {
        samples.push_back(p);
    }
    if (erasing_) {
        hasLastErase_ = true;
        lastErasePt_ = p;
    }
    auto& strokes = currentPage().strokes;
    if (strokes.empty()) return;
    constexpr double kHitRadius = 28.0;
    constexpr double kHitRadiusSq = kHitRadius * kHitRadius;
    int qMinX = INT_MAX, qMinY = INT_MAX, qMaxX = INT_MIN, qMaxY = INT_MIN;
    for (const Point& q : samples) {
        qMinX = std::min(qMinX, q.x);
        qMinY = std::min(qMinY, q.y);
        qMaxX = std::max(qMaxX, q.x);
        qMaxY = std::max(qMaxY, q.y);
    }
    const int hitPad = static_cast<int>(kHitRadius) + 2;
    const Rect queryBox{qMinX - hitPad, qMinY - hitPad, (qMaxX - qMinX) + 2 * hitPad + 1,
                        (qMaxY - qMinY) + 2 * hitPad + 1};
    Rect erasedDirty;
    bool erasedColored = false;
    const size_t before = strokes.size();
    strokes.erase(std::remove_if(strokes.begin(), strokes.end(),
                                 [&](const ScribbleStroke& st) {
                                     if (st.pts.empty()) return true;
                                     const Rect sb = strokeBounds(st);
                                     if (sb.empty() || sb.intersected(queryBox).empty()) return false;
                                     bool hit = false;
                                     if (st.pts.size() == 1) {
                                         const Point a = toPx(st.pts[0]);
                                         for (const Point& q : samples) {
                                             if (pointSegDistSq(q, a, a) <= kHitRadiusSq) {
                                                 hit = true;
                                                 break;
                                             }
                                         }
                                     } else {
                                         for (size_t i = 0; i + 1 < st.pts.size() && !hit; ++i) {
                                             const Point a = toPx(st.pts[i]);
                                             const Point b = toPx(st.pts[i + 1]);
                                             for (const Point& q : samples) {
                                                 if (pointSegDistSq(q, a, b) <= kHitRadiusSq) {
                                                     hit = true;
                                                     break;
                                                 }
                                             }
                                         }
                                     }
                                     if (hit) {
                                         erasedDirty = erasedDirty.united(sb);
                                         if (st.tool == ScribbleTool::Highlighter || (color_ && st.color != "#000000"))
                                             erasedColored = true;
                                     }
                                     return hit;
                                 }),
                  strokes.end());
    if (strokes.size() != before) {
        currentPage().modifiedMs = nav.nowMs();
        dirtySave_ = true;
        lastStrokeEndMs_ = nav.nowMs();
        nav.wakeAt(lastStrokeEndMs_ + kSaveDebounceMs);
        if (!erasedDirty.empty()) {
            if (erasing_) {
                nav.damage(erasedDirty, Waveform::Fast);
                const Rect padded{erasedDirty.x - 4, erasedDirty.y - 4, erasedDirty.w + 8, erasedDirty.h + 8};
                queueSettleRect(padded, erasedColored);
                nav.wakeAt(lastStrokeEndMs_ + kColorSettleMs);
            } else {
                nav.damage(erasedDirty, erasedColored ? Waveform::Quality : Waveform::Ui);
            }
        }
        if (strokes.empty()) {
            if (!erasing_) clearPendingSettle();
            nav.damage(undoRect(), Waveform::Ui);
        }
    }
}

bool ScribbleDrawer::finishDelete(bool adjustPins, Nav& nav) {
    const int deletedPage1Based = page_ + 1;
    deleteModalOpen_ = false;
    clearPendingSettle();
    doc_.pages.erase(doc_.pages.begin() + page_);
    if (doc_.pages.empty()) {
        // Deleting the last page removes the entire scratchpad instead of leaving a stuck empty page 1.
        doc_.pages.push_back({"sc-" + std::to_string(nav.nowMs()), ScribbleGrid::Dots, {}, defaultSize_, 0});
        page_ = 0;
        scrollY_ = 0;
        dirtySave_ = false;
        if (cb_.onPageDeleted) cb_.onPageDeleted(deletedPage1Based, adjustPins);
        if (cb_.onDeletedAll) cb_.onDeletedAll();
        return true;
    }
    if (page_ >= static_cast<int>(doc_.pages.size())) {
        page_ = static_cast<int>(doc_.pages.size()) - 1;
    }
    scrollY_ = 0;
    if (cb_.onPageDeleted) cb_.onPageDeleted(deletedPage1Based, adjustPins);
    persist(true);
    nav.redrawAll(Waveform::Quality);
    return false;
}

bool ScribbleDrawer::onPen(const PenEvent& p, Nav& nav) {
    const bool lift = p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave;
    if (lift) {
        if (drawing_) {
            endStroke(nav);
            return true;
        }
        if (erasing_) {
            erasing_ = false;
            hasLastErase_ = false;
            if (!pendingSettleRects_.empty()) nav.wakeAt(lastStrokeEndMs_ + kColorSettleMs);
            return true;
        }
        return false;
    }
    if (p.type == PenEvent::Type::Near) return false;
    if (pinArmed_ || hasModal()) return false;
    if (p.type == PenEvent::Type::Down) {
        if (!pageSheetRect().contains(p.pos)) return false;
        const Tool eff = p.eraser ? Tool::Eraser : (p.button ? sideButtonTool_ : tool_);
        if (eff == Tool::Eraser) {
            erasing_ = true;
            hasLastErase_ = false;
            eraseAt(p.pos, nav);
            return true;
        }
        beginStroke(p.pos, nav, eff, p.button);
        return true;
    }
    if (p.type == PenEvent::Type::Move) {
        if (erasing_) {
            if (pageSheetRect().contains(p.pos)) eraseAt(p.pos, nav);
            return true;
        }
        if (drawing_) {
            if (pageSheetRect().contains(p.pos)) extendStroke(p.pos, nav);
            return true;
        }
    }
    return false;
}

ScribbleDrawer::Result ScribbleDrawer::onGesture(const Gesture& g, Nav& nav) {
    // Delete-page modal takes all taps while open.
    if (deleteModalOpen_) {
        if (g.type != GestureType::Tap) return Result::Open;
        const bool hasRefs = deleteOnThis_ > 0 || deleteAfter_ > 0;
        if (hasRefs) {
            if (deleteButtonRect(0).contains(g.pos)) {
                return finishDelete(true, nav) ? Result::Closed : Result::Open;
            }
            if (deleteButtonRect(1).contains(g.pos)) {
                return finishDelete(false, nav) ? Result::Closed : Result::Open;
            }
            if (deleteButtonRect(2).contains(g.pos) || !deleteModalRect().contains(g.pos)) {
                deleteModalOpen_ = false;
                nav.redrawAll(Waveform::Quality);
                return Result::Open;
            }
        } else {
            if (deleteButtonRect(0).contains(g.pos)) {
                return finishDelete(false, nav) ? Result::Closed : Result::Open;
            }
            if (deleteButtonRect(1).contains(g.pos) || !deleteModalRect().contains(g.pos)) {
                deleteModalOpen_ = false;
                nav.redrawAll(Waveform::Quality);
                return Result::Open;
            }
        }
        return Result::Open;
    }

    // Swipes inside the scratchpad: Up/Down scrolls along the fixed-size page (e.g. A4);
    // Left/Right navigates between existing scratch pages.
    if (g.type == GestureType::Swipe && !hasModal() && !pinArmed_) {
        if (g.dir == Direction::Up || g.dir == Direction::Down) {
            const int step = std::max(120, canvasRect().h * 70 / 100);
            scrollBy(g.dir == Direction::Up ? +step : -step, nav);
        } else if (g.dir == Direction::Left && page_ + 1 < pageCount()) {
            if (goToPage(page_ + 2)) nav.damage(rect(), Waveform::Quality);
        } else if (g.dir == Direction::Right && page_ > 0) {
            if (goToPage(page_)) nav.damage(rect(), Waveform::Quality);
        }
        return Result::Open;
    }

    // Finger drawing inside pageSheetRect() (disabled on pen-enabled Kindles so hands/fingers never draw).
    if (allowFingerDraw_ && !hasModal() && !pinArmed_) {
        if (g.type == GestureType::DragStart && pageSheetRect().contains(g.start) &&
            !(maxScrollY() > 0 && scrollTrackRect().contains(g.start))) {
            fingerDrawing_ = true;
            if (tool_ == Tool::Eraser) {
                erasing_ = true;
                hasLastErase_ = false;
                eraseAt(g.start, nav);
                eraseAt(g.pos, nav);
            } else {
                beginStroke(g.start, nav);
                extendStroke(g.pos, nav);
            }
            return Result::Open;
        }
        if (fingerDrawing_ && g.type == GestureType::DragMove) {
            if (erasing_) {
                if (pageSheetRect().contains(g.pos)) eraseAt(g.pos, nav);
            } else if (pageSheetRect().contains(g.pos)) {
                extendStroke(g.pos, nav);
            }
            return Result::Open;
        }
        if (fingerDrawing_ && (g.type == GestureType::DragEnd || g.type == GestureType::LongPressUp)) {
            fingerDrawing_ = false;
            if (erasing_) {
                erasing_ = false;
                hasLastErase_ = false;
                if (!pendingSettleRects_.empty()) nav.wakeAt(lastStrokeEndMs_ + kColorSettleMs);
            } else {
                endStroke(nav);
            }
            return Result::Open;
        }
    }

    if (g.type != GestureType::Tap) return Result::Open;

    // Colour & Thickness popover
    if (colourOpen_) {
        const Rect p = colourPopoverRect();
        if (p.contains(g.pos)) {
            const auto* pal = tool_ == Tool::Highlighter ? kHlPalette : kInkPalette;
            for (int i = 0; i < kPaletteCount; ++i) {
                if (colourSwatchRect(i).contains(g.pos)) {
                    if (tool_ == Tool::Highlighter) hlColor_ = pal[i].hex;
                    else {
                        inkColor_ = pal[i].hex;
                        if (tool_ == Tool::Eraser) tool_ = Tool::Pen;
                    }
                    colourOpen_ = false;
                    nav.damage(rect(), Waveform::Quality);
                    return Result::Open;
                }
            }
            for (int i = 0; i < 3; ++i) {
                if (thicknessRect(i).contains(g.pos)) {
                    widthIdx_ = i;
                    nav.damage(p, Waveform::Ui);
                    return Result::Open;
                }
            }
            return Result::Open;
        }
        colourOpen_ = false;
        nav.damage(rect(), Waveform::Quality);
        if (!barRect().contains(g.pos)) return Result::Open;
    }

    // Overflow popover (⋯)
    if (menuOpen_) {
        const Rect m = overflowMenuRect();
        if (m.contains(g.pos)) {
            if (overflowRowRect(0).contains(g.pos)) {
                clearPendingSettle();
                auto& gr = currentPage().grid;
                gr = gr == ScribbleGrid::Dots ? ScribbleGrid::Ruled : gr == ScribbleGrid::Ruled ? ScribbleGrid::Blank : ScribbleGrid::Dots;
                currentPage().modifiedMs = nav.nowMs();
                persist(true);
                nav.damage(rect(), Waveform::Quality);
                return Result::Open;
            }
            if (overflowRowRect(1).contains(g.pos)) {
                clearPendingSettle();
                const ScribblePageSize oldSize = currentPage().size;
                const ScribblePageSize nextSize =
                    oldSize == ScribblePageSize::A4        ? ScribblePageSize::Letter
                    : oldSize == ScribblePageSize::Letter  ? ScribblePageSize::A5
                    : oldSize == ScribblePageSize::A5      ? ScribblePageSize::HalfLetter
                                                           : ScribblePageSize::A4;
                const double scaleY = scribblePageDims(oldSize).aspect() / scribblePageDims(nextSize).aspect();
                for (auto& st : currentPage().strokes) {
                    for (auto& pt : st.pts) {
                        pt.y = std::clamp(static_cast<float>(pt.y * scaleY), 0.0f, 1.0f);
                    }
                }
                currentPage().size = nextSize;
                defaultSize_ = nextSize;
                currentPage().modifiedMs = nav.nowMs();
                scrollY_ = std::clamp(scrollY_, 0, maxScrollY());
                if (cb_.onDefaultSizeChanged) cb_.onDefaultSizeChanged(nextSize);
                persist(true);
                nav.damage(rect(), Waveform::Quality);
                return Result::Open;
            }
            if (overflowRowRect(2).contains(g.pos)) {
                sideButtonTool_ =
                    sideButtonTool_ == Tool::Eraser        ? Tool::Highlighter
                    : sideButtonTool_ == Tool::Highlighter ? Tool::Marker
                    : sideButtonTool_ == Tool::Marker      ? Tool::Pen
                                                           : Tool::Eraser;
                if (cb_.onSideButtonChanged) cb_.onSideButtonChanged(sideButtonTool_);
                nav.damage(m, Waveform::Ui);
                return Result::Open;
            }
            if (overflowRowRect(3).contains(g.pos)) {
                menuOpen_ = false;
                clearPendingSettle();
                if (!currentPage().strokes.empty()) {
                    currentPage().strokes.clear();
                    currentPage().modifiedMs = nav.nowMs();
                    persist(true);
                }
                nav.damage(rect(), Waveform::Quality);
                return Result::Open;
            }
            if (overflowRowRect(4).contains(g.pos)) {
                menuOpen_ = false;
                deleteOnThis_ = deleteAfter_ = 0;
                if (cb_.countPinRefs) {
                    const auto [onThis, after] = cb_.countPinRefs(page_ + 1);
                    deleteOnThis_ = onThis;
                    deleteAfter_ = after;
                }
                deleteModalOpen_ = true;
                nav.damage(deleteModalRect().united(m), Waveform::Ui);
                return Result::Open;
            }
            return Result::Open;
        }
        menuOpen_ = false;
        nav.damage(rect(), Waveform::Quality);
        if (!barRect().contains(g.pos)) return Result::Open;
    }

    // Toolbar buttons
    if (barRect().contains(g.pos)) {
        if (closeRect().contains(g.pos)) {
            flushPersist();
            clearPendingSettle();
            pinArmed_ = false;
            return Result::Closed;
        }
        if (expandRect().contains(g.pos)) {
            clearPendingSettle();
            expanded_ = !expanded_;
            scrollY_ = std::clamp(scrollY_, 0, maxScrollY());
            nav.redrawAll(Waveform::Quality);
            return Result::Open;
        }
        if (prevRect().contains(g.pos) && page_ > 0) {
            flushPersist();
            clearPendingSettle();
            --page_;
            scrollY_ = 0;
            pinArmed_ = false;
            nav.damage(rect(), Waveform::Quality);
            return Result::Open;
        }
        if (pageNumRect().contains(g.pos) && doc_.pages.size() > 1) {
            flushPersist();
            clearPendingSettle();
            pinArmed_ = false;
            return Result::RequestGoToPage;
        }
        if (nextRect().contains(g.pos) && page_ + 1 < static_cast<int>(doc_.pages.size())) {
            flushPersist();
            clearPendingSettle();
            ++page_;
            scrollY_ = 0;
            pinArmed_ = false;
            nav.damage(rect(), Waveform::Quality);
            return Result::Open;
        }
        if (addPageRect().contains(g.pos)) {
            clearPendingSettle();
            doc_.pages.push_back(
                {"sc-" + std::to_string(nav.nowMs()), currentPage().grid, {}, defaultSize_, nav.nowMs()});
            page_ = static_cast<int>(doc_.pages.size()) - 1;
            scrollY_ = 0;
            pinArmed_ = false;
            persist(true);
            nav.damage(rect(), Waveform::Quality);
            return Result::Open;
        }
        if (penRect().contains(g.pos)) {
            tool_ = Tool::Pen;
            nav.damage(barRect(), Waveform::Ui);
            return Result::Open;
        }
        if (markerRect().contains(g.pos)) {
            tool_ = Tool::Marker;
            nav.damage(barRect(), Waveform::Ui);
            return Result::Open;
        }
        if (highlighterRect().contains(g.pos)) {
            tool_ = Tool::Highlighter;
            nav.damage(barRect(), Waveform::Ui);
            return Result::Open;
        }
        if (eraserRect().contains(g.pos)) {
            tool_ = Tool::Eraser;
            nav.damage(barRect(), Waveform::Ui);
            return Result::Open;
        }
        if (colourRect().contains(g.pos)) {
            colourOpen_ = true;
            nav.damage(colourPopoverRect().united(barRect()), Waveform::Ui);
            return Result::Open;
        }
        if (undoRect().contains(g.pos) && canUndo()) {
            const ScribbleStroke removed = currentPage().strokes.back();
            const Rect dirty = strokeBounds(removed);
            const bool colored = removed.tool == ScribbleTool::Highlighter || (color_ && removed.color != "#000000");
            currentPage().strokes.pop_back();
            currentPage().modifiedMs = nav.nowMs();
            persist(true);
            if (!dirty.empty()) nav.damage(dirty, colored ? Waveform::Quality : Waveform::Ui);
            if (currentPage().strokes.empty()) {
                clearPendingSettle();
                nav.damage(undoRect(), Waveform::Ui);
            }
            return Result::Open;
        }
        if (pinRect().contains(g.pos)) {
            pinArmed_ = !pinArmed_;
            nav.damage(barRect(), Waveform::Ui);
            return Result::RequestPin;
        }
        if (moreRect().contains(g.pos)) {
            menuOpen_ = true;
            nav.damage(overflowMenuRect().united(barRect()), Waveform::Ui);
            return Result::Open;
        }
    }

    // Tapping the right-edge scroll track scrolls up/down on finger-only devices too.
    if (maxScrollY() > 0 && scrollTrackRect().contains(g.pos) && !pinArmed_) {
        const Rect c = canvasRect();
        const int step = std::max(120, c.h * 70 / 100);
        scrollBy(g.pos.y < c.y + c.h / 2 ? -step : +step, nav);
        return Result::Open;
    }

    // Tap inside pageSheetRect with Eraser erases a single stroke; with Pen/Marker draws a dot (finger-only devices).
    if (allowFingerDraw_ && pageSheetRect().contains(g.pos) && !pinArmed_) {
        if (tool_ == Tool::Eraser) {
            eraseAt(g.pos, nav);
        } else {
            beginStroke(g.pos, nav);
            endStroke(nav);
        }
    }
    return Result::Open;
}

}  // namespace zk
