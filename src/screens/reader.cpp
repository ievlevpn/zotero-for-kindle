#include "screens/reader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>
#include <thread>

#include <nlohmann/json.hpp>

#include "app/settings_store.h"
#include "core/log.h"
#include "docs/scribble_pdf.h"
#include "docs/trim_box.h"
#include "screens/annotation_bar.h"
#include "screens/book_search.h"
#include "screens/goto_page.h"
#include "screens/note_popup.h"
#include "plugins/events.h"
#include "plugins/identifiers.h"
#include "screens/reader_menus.h"
#include "screens/scribble_drawer.h"
#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/text_edit.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }
constexpr int kFooterH = 60;
constexpr int kTrimBarH = 164;
constexpr float kMinTrimFrac = 0.15f;
constexpr int kWordsPerMinute = 250;

std::string layoutKey(const std::string& itemKey) { return "layout:" + itemKey; }

// What follows from the window and the book: the page is the window above the footer; an EPUB
// in landscape gets two columns; margins are a share of a column's width.
void fitLayout(Layout& l, DocType type, int twoColumns, bool hideFooter = false) {
    l.width = W();
    l.height = H() - (hideFooter ? 0 : kFooterH);
    // Two columns: EPUBs in landscape, by default only on big screens (Pavel), or as chosen.
    const bool wantTwo = twoColumns < 0 ? l.width >= 2000 : twoColumns == 1;
    l.columns = type == DocType::Epub && l.width > l.height && wantTwo ? 2 : 1;
    l.marginPx = marginPxFor(l.marginLevel, l.width / l.columns);
}

Layout loadLayout(Library& lib, const std::string& itemKey, DocType type, int twoColumns, bool hideFooter = false) {
    Layout l;
    auto j = itemKey.empty() ? nlohmann::json{} : nlohmann::json::parse(lib.metaValue(layoutKey(itemKey)), nullptr, false);
    if (j.is_object()) {
        l.font = j.value("font", l.font);
        l.sizePt = j.value("sizePt", l.sizePt);
        l.lineSpacingPct = j.value("lineSpacingPct", l.lineSpacingPct);
        if (j.contains("marginLevel") && j["marginLevel"].is_number_integer()) l.marginLevel = j["marginLevel"].get<int>();
        else if (j.contains("marginPx") && j["marginPx"].is_number_integer())  // saved before margins were sizes
            l.marginLevel = marginLevelFor(j["marginPx"].get<int>(), 1236);
        l.trimMargins = j.value("trimMargins", false);
        const float tx0 = j.value("trimX0", 0.0f);
        const float ty0 = j.value("trimY0", 0.0f);
        const float tx1 = j.value("trimX1", 0.0f);
        const float ty1 = j.value("trimY1", 0.0f);
        if (tx0 >= 0.0f && ty0 >= 0.0f && tx1 <= 1.0f && ty1 <= 1.0f && tx1 - tx0 >= 0.10f && ty1 - ty0 >= 0.10f) {
            l.trimX0 = tx0;
            l.trimY0 = ty0;
            l.trimX1 = tx1;
            l.trimY1 = ty1;
        }
        l.columnView = j.value("columnView", false);
    }
    fitLayout(l, type, twoColumns, hideFooter);
    return l;
}

void saveLayout(Library& lib, const std::string& itemKey, const Layout& l) {
    if (itemKey.empty()) return;
    nlohmann::json j{{"font", l.font},
                     {"sizePt", l.sizePt},
                     {"marginLevel", l.marginLevel},
                     {"lineSpacingPct", l.lineSpacingPct},
                     {"trimMargins", l.trimMargins},
                     {"columnView", l.columnView}};
    if (l.hasTrimBox()) {
        auto r4 = [](float v) { return std::round(static_cast<double>(std::clamp(v, 0.0f, 1.0f)) * 10000.0) / 10000.0; };
        j["trimX0"] = r4(l.trimX0);
        j["trimY0"] = r4(l.trimY0);
        j["trimX1"] = r4(l.trimX1);
        j["trimY1"] = r4(l.trimY1);
    }
    lib.setMetaValue(layoutKey(itemKey), j.dump());
}

// The page's pixels into the canvas, inside its paint region (and optional clip) only.
void blit(Canvas& c, const PageImage& img, int y0, Rect clip = {}) {
    Rect r = Rect{0, y0, img.width, img.height}.intersected(c.paintRegion());
    if (!clip.empty()) r = r.intersected(clip);
    if (r.empty()) return;
    cairo_surface_flush(c.surface());
    unsigned char* data = cairo_image_surface_get_data(c.surface());
    const int stride = cairo_image_surface_get_stride(c.surface());
    for (int cy = r.y; cy < r.y + r.h; ++cy) {
        auto* row = reinterpret_cast<uint32_t*>(data + cy * stride) + r.x;
        const size_t y = static_cast<size_t>(cy - y0);
        if (!img.rgb.empty()) {  // a color page (a color screen)
            const uint8_t* src = img.rgb.data() + (y * img.width + r.x) * 3;
            for (int x = 0; x < r.w; ++x, src += 3) row[x] = 0xff000000u | (src[0] << 16) | (src[1] << 8) | src[2];
            continue;
        }
        const uint8_t* src = img.gray.data() + y * img.width + r.x;
        for (int x = 0; x < r.w; ++x) row[x] = 0xff000000u | (src[x] * 0x010101u);
    }
    cairo_surface_mark_dirty_rectangle(c.surface(), r.x, r.y, r.w, r.h);
}

// An area's frame: its colour's shade made darker, so even yellow shows as a line on e-ink while
// the colours stay apart (yellow 121, red 94, purple 88).
uint8_t areaFrameShade(uint8_t shade) { return static_cast<uint8_t>(shade * 55 / 100); }

// A sticky note's icon as drawn: a square at its box's top-left, the size of Zotero's icon.
Rect noteIcon(const Rect& r) {
    const int s = std::clamp(std::min(r.w, r.h), 36, 60);
    return {r.x, r.y, s, s};
}

// The four edges of a frame drawn `w` px wide around `r`, padded: what a moving frame repaints.
std::vector<Rect> frameEdges(Rect r, int w) {
    if (r.empty()) return {};
    const int p = w + 4;
    return {{r.x - p, r.y - p, r.w + 2 * p, 2 * p},
            {r.x - p, r.y + r.h - p, r.w + 2 * p, 2 * p},
            {r.x - p, r.y - p, 2 * p, r.h + 2 * p},
            {r.x + r.w - p, r.y - p, 2 * p, r.h + 2 * p}};
}

// Merge overlapping/coincident edge strips of the same orientation so stationary edges aren't
// refreshed twice on e-ink while dragging an area or zoom box.
void mergeEdges(std::vector<Rect>& rects) {
    auto sameAxisOverlap = [](const Rect& a, const Rect& b) {
        if (a.intersected(b).empty()) return false;
        const bool aHoriz = a.w >= a.h, bHoriz = b.w >= b.h;
        return aHoriz == bHoriz;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < rects.size(); ++i) {
            for (size_t j = i + 1; j < rects.size(); ++j) {
                if (sameAxisOverlap(rects[i], rects[j])) {
                    rects[i] = rects[i].united(rects[j]);
                    rects.erase(rects.begin() + static_cast<long>(j));
                    changed = true;
                    break;
                }
            }
            if (changed) break;
        }
    }
}

// Where a highlight box draws (a text box's words and a note's icon may reach past its rect), with
// a little room for antialiasing.
Rect drawnRect(const HighlightBox& b) {
    Rect r = b.rect;
    if (b.kind == HighlightBox::Kind::Text) r = {r.x, r.y, std::max(r.w, 40), std::max(r.h, b.fontPx + 8)};
    if (b.kind == HighlightBox::Kind::Note) r = r.united(noteIcon(b.rect));
    if (b.kind == HighlightBox::Kind::Highlight && b.hasComment)
        r = r.united({b.rect.x + b.rect.w - 6, b.rect.y - 8, 22, 24});
    return {r.x - 6, r.y - 6, r.w + 12, r.h + 12};
}

bool sameBox(const HighlightBox& a, const HighlightBox& b) {
    return a.annotationKey == b.annotationKey && a.rect == b.rect && a.shade == b.shade && a.underline == b.underline &&
           a.kind == b.kind && a.text == b.text && a.fontPx == b.fontPx && a.paths == b.paths &&
           a.smoothPaths == b.smoothPaths && a.strokePx == b.strokePx && a.color == b.color &&
           a.hasComment == b.hasComment;
}

// What changed between two sets of highlight boxes: the boxes only one of them has, where they draw.
std::vector<Rect> changedBoxes(const std::vector<HighlightBox>& before, const std::vector<HighlightBox>& after) {
    std::vector<Rect> out;
    auto missing = [&](const std::vector<HighlightBox>& from, const std::vector<HighlightBox>& in) {
        for (const auto& b : from)
            if (std::none_of(in.begin(), in.end(), [&](const HighlightBox& o) { return sameBox(b, o); })) out.push_back(drawnRect(b));
    };
    missing(before, after);
    missing(after, before);
    return out;
}

void appendSmoothStroke(cairo_t* cr, const std::vector<StrokeVec2>& pts) {
    if (pts.empty()) return;
    cairo_move_to(cr, pts[0].x, pts[0].y);
    if (pts.size() == 1) {
        cairo_line_to(cr, pts[0].x + 0.1, pts[0].y);
        return;
    }
    const auto segs = buildSmoothStrokePath(pts);
    for (const auto& seg : segs) {
        if (seg.line) cairo_line_to(cr, seg.end.x, seg.end.y);
        else cairo_curve_to(cr, seg.c1.x, seg.c1.y, seg.c2.x, seg.c2.y, seg.end.x, seg.end.y);
    }
}

void appendSmoothStroke(cairo_t* cr, const std::vector<Point>& path) {
    if (path.empty()) return;
    std::vector<StrokeVec2> pts;
    pts.reserve(path.size());
    for (const Point& p : path) pts.push_back({static_cast<double>(p.x), static_cast<double>(p.y)});
    appendSmoothStroke(cr, pts);
}

// A colour (0xRRGGBB) as cairo's source.
void rgb(cairo_t* cr, uint32_t c) {
    cairo_set_source_rgb(cr, ((c >> 16) & 0xff) / 255.0, ((c >> 8) & 0xff) / 255.0, (c & 0xff) / 255.0);
}

void strokeFrame(cairo_t* cr, Rect r, uint8_t shade, int w, std::optional<uint32_t> colour = std::nullopt) {
    if (colour) rgb(cr, *colour);
    else gray(cr, shade);
    cairo_set_line_width(cr, w);
    cairo_rectangle(cr, r.x + w / 2.0, r.y + w / 2.0, r.w - w, r.h - w);
    cairo_stroke(cr);
}

// The pixels of `r` multiplied by `tint` (0xRRGGBB), channel by channel: paper takes the tint, ink stays black.
void multiply(unsigned char* data, int stride, Rect r, uint32_t tint) {
    const uint32_t tr = (tint >> 16) & 0xff, tg = (tint >> 8) & 0xff, tb = tint & 0xff;
    for (int y = r.y; y < r.y + r.h; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(data + y * stride);
        for (int x = r.x; x < r.x + r.w; ++x) {
            const uint32_t p = row[x];
            row[x] = 0xff000000u | (((p >> 16) & 0xff) * tr / 255) << 16 | (((p >> 8) & 0xff) * tg / 255) << 8 | (p & 0xff) * tb / 255;
        }
    }
}

// An area's tint on a color screen: its colour 15% over white, a third of a highlight's 45% (as in gray).
uint32_t areaTint(const std::string& colour) {
    const uint32_t c = zoteroRgb(colour);
    uint32_t out = 0;
    for (int shift : {16, 8, 0}) out |= static_cast<uint32_t>(0.15 * ((c >> shift) & 0xff) + 0.85 * 255 + 0.5) << shift;
    return out;
}

// Zotero highlights (read-only): the page under the box is multiplied by the shade, so paper
// darkens and ink stays black; underlines are a bar under the text. `color` (a color screen):
// multiplied by the colour's tint instead (highlightTint), and underlines, areas' frames, notes'
// icons and ink in the colour itself.
void drawHighlights(Canvas& c, const std::vector<HighlightBox>& boxes, bool color,
                    const std::map<std::string, int>& scribblePins, int activeScribblePage, int panY = 0,
                    Rect clip = {}) {
    if (boxes.empty()) return;
    const Rect viewClip = clip.empty() ? ReaderScreen::pageArea() : clip;
    cairo_surface_flush(c.surface());
    unsigned char* data = cairo_image_surface_get_data(c.surface());
    const int stride = cairo_image_surface_get_stride(c.surface());
    for (const auto& b : boxes) {
        const Rect shifted{b.rect.x, b.rect.y - panY, b.rect.w, b.rect.h};
        const Rect r = shifted.intersected(viewClip).intersected(c.paintRegion());
        if (!r.empty() && b.kind == HighlightBox::Kind::Image && color) {
            multiply(data, stride, r, areaTint(b.color));
            continue;
        }
        if (!r.empty() && b.kind == HighlightBox::Kind::Image) {  // an area: a light tint (its frame below)
            const uint32_t tint = 255 - (255 - b.shade) / 3;
            for (int y = r.y; y < r.y + r.h; ++y) {
                auto* row = reinterpret_cast<uint32_t*>(data + y * stride);
                for (int x = r.x; x < r.x + r.w; ++x) {
                    const uint32_t v = (row[x] & 0xff) * tint / 255;
                    row[x] = 0xff000000u | (v << 16) | (v << 8) | v;
                }
            }
            continue;
        }
        if (r.empty() || b.kind != HighlightBox::Kind::Highlight) continue;  // drawn below, with cairo
        if (b.underline) {
            const uint32_t bar = color ? 0xff000000u | zoteroRgb(b.color) : 0xff3c3c3cu;
            // At the bottom of the box itself (r may be cut by the paint region), inside r's rows
            // and the region's.
            const Rect box = shifted.intersected(viewClip);
            const Rect region = c.paintRegion().intersected(viewClip);
            const int bottom = box.y + box.h;
            for (int y = std::max({r.y, bottom - 5, region.y}); y < bottom + 1 && y < region.y + region.h && y < c.height(); ++y) {
                auto* row = reinterpret_cast<uint32_t*>(data + y * stride);
                for (int x = r.x; x < r.x + r.w; ++x) row[x] = bar;
            }
            continue;
        }
        if (color) {
            multiply(data, stride, r, highlightTint(b.color));
            continue;
        }
        for (int y = r.y; y < r.y + r.h; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(data + y * stride);
            for (int x = r.x; x < r.x + r.w; ++x) {
                const uint32_t v = (row[x] & 0xff) * b.shade / 255;
                row[x] = 0xff000000u | (v << 16) | (v << 8) | v;
            }
        }
    }
    cairo_surface_mark_dirty(c.surface());

    // Text boxes, sticky notes, image areas, ink (PDF), and quiet superscript comment dots.
    cairo_t* cr = c.cr();
    cairo_save(cr);
    const Rect cairoClip = viewClip.intersected(c.paintRegion());
    cairo_rectangle(cr, cairoClip.x, cairoClip.y, cairoClip.w, cairoClip.h);
    cairo_clip(cr);
    if (panY != 0) cairo_translate(cr, 0, -panY);
    std::vector<const HighlightBox*> commentEnds;
    for (const auto& b : boxes) {
        if (b.kind == HighlightBox::Kind::Highlight && b.hasComment && !b.rect.empty()) {
            auto it = std::find_if(commentEnds.begin(), commentEnds.end(),
                                   [&](const HighlightBox* o) { return o->annotationKey == b.annotationKey; });
            if (it != commentEnds.end()) *it = &b;
            else commentEnds.push_back(&b);
        }
        switch (b.kind) {
            case HighlightBox::Kind::Highlight:
                break;
            case HighlightBox::Kind::Text:  // its words at their size (pt at 300 dpi from px), in ink
                drawText(cr, b.text, {kSans, std::max(4.0, b.fontPx * 72.0 / 300.0), 400, false, kInk},
                         {b.rect.x, b.rect.y, std::max(b.rect.w, 40), std::max(b.rect.h, b.fontPx + 8)}, 20);
                break;
            case HighlightBox::Kind::Note: {  // the panel's Add note icon, or a scribble-pin badge
                const Rect nr = noteIcon(b.rect);
                const int s = nr.w;
                if (auto sp = scribblePins.find(b.annotationKey); sp != scribblePins.end()) {
                    const bool active = activeScribblePage > 0 && sp->second == activeScribblePage;
                    cairo_save(cr);
                    roundedRect(cr, nr.x + 1.5, nr.y + 1.5, s - 3, s - 3, 10);
                    if (active) gray(cr, kInk);
                    else if (color) rgb(cr, highlightTint(b.color));
                    else gray(cr, 255);
                    cairo_fill_preserve(cr);
                    gray(cr, kInk);
                    cairo_set_line_width(cr, 3);
                    cairo_stroke(cr);
                    // Tiny top-right corner nib distinguishing scribble pins from plain sticky notes.
                    const double nib = std::max(8.0, s * 0.24);
                    cairo_move_to(cr, nr.x + s - 3 - nib, nr.y + 3);
                    cairo_line_to(cr, nr.x + s - 3, nr.y + 3);
                    cairo_line_to(cr, nr.x + s - 3, nr.y + 3 + nib);
                    cairo_close_path(cr);
                    gray(cr, active ? 255 : kInk);
                    cairo_fill(cr);
                    centredText(cr, std::to_string(sp->second), {kSans, 6.8, 700, false, active ? uint8_t{255} : kInk}, nr);
                    cairo_restore(cr);
                    break;
                }
                const double l = b.rect.x + 1.5, t = b.rect.y + 1.5, r = b.rect.x + s - 1.5, btm = b.rect.y + s - 1.5;
                const double fold = s * 0.37;
                cairo_save(cr);
                cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_move_to(cr, l, t);
                cairo_line_to(cr, r, t);
                cairo_line_to(cr, r, btm - fold);
                cairo_line_to(cr, r - fold, btm);
                cairo_line_to(cr, l, btm);
                cairo_close_path(cr);
                if (color) rgb(cr, zoteroRgb(b.color));
                else gray(cr, b.shade);
                cairo_fill_preserve(cr);
                gray(cr, kInk);
                cairo_set_line_width(cr, 3);
                cairo_stroke(cr);
                cairo_move_to(cr, r, btm - fold);  // the folded corner
                cairo_line_to(cr, r - fold, btm - fold);
                cairo_line_to(cr, r - fold, btm);
                cairo_stroke(cr);
                cairo_restore(cr);
                break;
            }
            case HighlightBox::Kind::Image:  // the area: a 3 px frame, its colour as a darker shade (or itself)
                if (color) rgb(cr, zoteroRgb(b.color));
                else gray(cr, areaFrameShade(b.shade));
                cairo_set_line_width(cr, 3);
                cairo_rectangle(cr, b.rect.x + 1.5, b.rect.y + 1.5, b.rect.w - 3, b.rect.h - 3);
                cairo_stroke(cr);
                break;
            case HighlightBox::Kind::Ink:
                if (color && !b.color.empty()) rgb(cr, zoteroRgb(b.color));
                else gray(cr, kInk);
                cairo_set_line_width(cr, b.strokePx);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                if (b.smoothPaths.size() == b.paths.size() && !b.smoothPaths.empty()) {
                    for (const auto& path : b.smoothPaths) appendSmoothStroke(cr, path);
                } else {
                    for (const auto& path : b.paths) appendSmoothStroke(cr, path);
                }
                cairo_stroke(cr);
                break;
        }
    }
    // Option A: quiet superscript dot at the top-right end of the last rect for commented highlights/underlines.
    for (const HighlightBox* b : commentEnds) {
        const double cx = std::min(b->rect.x + b->rect.w + 3.0, double(viewClip.x + viewClip.w - 9));
        const double cy = std::max(b->rect.y + 4.0, double(viewClip.y + panY + 9));
        cairo_new_path(cr);
        gray(cr, 255);
        cairo_arc(cr, cx, cy, 8.0, 0, 2 * M_PI);
        cairo_fill(cr);
        if (color) {
            const uint32_t v = zoteroRgb(b->color);
            cairo_set_source_rgb(cr, ((v >> 16) & 0xff) * 0.62 / 255.0, ((v >> 8) & 0xff) * 0.62 / 255.0,
                                 (v & 0xff) * 0.62 / 255.0);
        } else {
            gray(cr, kInk);
        }
        cairo_arc(cr, cx, cy, 5.5, 0, 2 * M_PI);
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

// Ink in its colour on a color screen (`colour`: 0xRRGGBB), else black.
void strokePaths(cairo_t* cr, const std::vector<std::vector<StrokeVec2>>& paths, int widthPx,
                 std::optional<uint32_t> colour = std::nullopt) {
    if (paths.empty()) return;
    if (colour) rgb(cr, *colour);
    else gray(cr, kInk);
    cairo_set_line_width(cr, widthPx);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (const auto& path : paths) appendSmoothStroke(cr, path);
    cairo_stroke(cr);
}

void strokePaths(cairo_t* cr, const std::vector<std::vector<Point>>& paths, int widthPx,
                 std::optional<uint32_t> colour = std::nullopt) {
    if (paths.empty()) return;
    if (colour) rgb(cr, *colour);
    else gray(cr, kInk);
    cairo_set_line_width(cr, widthPx);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (const auto& path : paths) appendSmoothStroke(cr, path);
    cairo_stroke(cr);
}

std::vector<StrokeVec2> smoothCapturedStroke(const std::vector<Point>& in) {
    std::vector<StrokeVec2> raw;
    raw.reserve(in.size());
    for (const Point& p : in) raw.push_back({static_cast<double>(p.x), static_cast<double>(p.y)});
    return smoothStrokePoints(raw, 0.45);
}

// Distance from p to the segment a-b, squared.
double distSq(Point p, Point a, Point b) {
    const double vx = b.x - a.x, vy = b.y - a.y, wx = p.x - a.x, wy = p.y - a.y;
    const double len = vx * vx + vy * vy;
    const double t = len > 0 ? std::clamp((wx * vx + wy * vy) / len, 0.0, 1.0) : 0.0;
    const double dx = wx - t * vx, dy = wy - t * vy;
    return dx * dx + dy * dy;
}

double distSq(Point p, StrokeVec2 a, StrokeVec2 b) {
    return stroke_detail::pointToSegDistSq({static_cast<double>(p.x), static_cast<double>(p.y)}, a, b);
}

bool pathNear(const std::vector<Point>& path, const std::vector<Point>& probe, double radius) {
    const double r2 = radius * radius;
    for (const Point& q : probe)
        for (size_t i = 0; i < path.size(); ++i)
            if (distSq(q, path[i], path[i + 1 < path.size() ? i + 1 : i]) <= r2) return true;
    return false;
}

bool pathNear(const std::vector<StrokeVec2>& path, const std::vector<Point>& probe, double radius) {
    const double r2 = radius * radius;
    for (const Point& q : probe)
        for (size_t i = 0; i < path.size(); ++i)
            if (distSq(q, path[i], path[i + 1 < path.size() ? i + 1 : i]) <= r2) return true;
    return false;
}

// The selection, shown inverted (white text on black), as Kindle shows it.
void drawSelection(Canvas& c, const std::vector<Rect>& rects, Rect clip = {}) {
    if (rects.empty()) return;
    const Rect viewClip = clip.empty() ? ReaderScreen::pageArea() : clip;
    cairo_surface_flush(c.surface());
    unsigned char* data = cairo_image_surface_get_data(c.surface());
    const int stride = cairo_image_surface_get_stride(c.surface());
    for (const Rect& box : rects) {
        const Rect r = box.intersected(viewClip).intersected(c.paintRegion());
        for (int y = r.y; y < r.y + r.h; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(data + y * stride);
            for (int x = r.x; x < r.x + r.w; ++x) row[x] = 0xff000000u | (~row[x] & 0x00ffffffu);
        }
    }
    cairo_surface_mark_dirty(c.surface());
}

Rect boundsOf(const std::vector<Rect>& rects) {
    Rect out;
    for (const Rect& r : rects) out = out.united(r);
    return out;
}

constexpr const char* kColourKey = "annotationColour";
constexpr const char* kPenModeKey = "penMode";  // "tap": the pen taps instead of writing
constexpr const char* kPenButtonKey = "penButton";  // "highlight": the side button highlights
constexpr const char* kInkColourKey = "inkColour";  // the pen's ink, a Zotero colour or "#000000"
constexpr const char* kPenOnKindleKey = "penUsed";  // "1": a pen has been used on this Kindle
constexpr int64_t kPalmTurnWaitMs = 300;  // a page-turn tap waits this long for the pen (a palm's)
constexpr int64_t kAfterPenMs = 1500;     // no finger page turns this soon after the pen
constexpr const char* kPenWidthKey = "penWidth";  // "0" thin, "1" medium (default), "2" thick

// What the page shows: not conflict copies (they sit over Zotero's version and are resolved in Notes).
std::vector<AnnotationRecord> pageAnnotations(Library& lib, const std::string& attachmentKey) {
    std::vector<AnnotationRecord> out;
    for (auto& a : lib.annotationsFor(attachmentKey))
        if (!a.conflict) out.push_back(std::move(a));
    return out;
}

}  // namespace

ReaderScreen::ReaderScreen(ItemRow row, std::string path, DocType type, WorkerFactory makeWorker, int flashEvery,
                           Lipc* lipc)
    : row_(std::move(row)), path_(std::move(path)), type_(type), web_(row_.badge == "WEB"), makeWorker_(std::move(makeWorker)),
      flashEvery_(flashEvery > 0 ? flashEvery : 6), lipc_(lipc) {}

ReaderScreen::~ReaderScreen() = default;

void ReaderScreen::onClose(Nav& nav) {
    if (result_) result_->stop();
    if (scribble_) {
        scribble_->cancelStroke();
        scribble_->flushPersist();
        if (!scribble_->hasContent()) {
            // Only clean up an unsynced local-only draft; never silently trash a synced remote Scribbles.pdf.
            if (auto rec = nav.library().scribbleDoc(row_.key);
                rec && rec->createdHere && nav.library().objectVersion(rec->attachmentKey) <= 0) {
                nav.library().deleteScribbleDoc(row_.key);
                scribbleAttKey_.clear();
            }
        } else {
            maybePushScribbleOnClose(nav);
        }
        scribble_.reset();
        scribblePinArmed_ = false;
        nav.setSystemInkRect({});
    }
    flushInk(nav);
    if (preview_) {
        if (auto cb = std::exchange(preview_->closedWithResult, nullptr)) {
            std::string action = previewCloseAction_;
            if (action.empty() && preview_->saveMode != PreviewSaveMode::None) action = "close";
            cb(PreviewCloseResult{std::move(action), previewAnnotations_});
        }
        if (auto cb = std::exchange(preview_->closed, nullptr)) cb();
    }
}

Rect ReaderScreen::pageArea() { return {0, 0, W(), H() - kFooterH}; }
Rect ReaderScreen::footerArea() { return {0, H() - kFooterH, W(), kFooterH}; }
Rect ReaderScreen::activePageArea() const { return {0, 0, W(), H() - (footerVisible() ? kFooterH : 0)}; }

void ReaderScreen::openScratch(Nav& nav) {
    closeMenus(nav);
    if (scribbleControls()) openScribble(nav, 0);
}

Rect ReaderScreen::backPillRect() { return {kMargin / 2, H() - 36 - 84, std::min(440, W() / 2), 84}; }
Rect ReaderScreen::backPillHitRect() {
    const Rect r = backPillRect();
    const int pad = 20;
    return Rect{r.x - pad, r.y - pad, r.w + 2 * pad, r.h + 2 * pad}.intersected({0, 0, W(), H()});
}
bool ReaderScreen::backPillShown() const {
    return !footerVisible() && !back_.empty() && image_ && !error_ && !menus_ && !trimEditing_ && !areaArmed_ && !zoomArmed_ &&
           !noteArmed_ && !scribblePinArmed_ && !areaDrawing_ && !scribble_ && !editor_ && !note_ && !selecting_ && !selection_ &&
           !bar_ && !notePopup_ && !paletteOpen_ && !linkPopup_ && !endPrompt_ && !(result_ && result_->shown());
}

Rect ReaderScreen::undoPillRect() { return {W() - kMargin / 2 - 200, H() - 36 - 84, 200, 84}; }
Rect ReaderScreen::undoPillHitRect() {
    const Rect r = undoPillRect();
    const int pad = 20;
    return Rect{r.x - pad, r.y - pad, r.w + 2 * pad, r.h + 2 * pad}.intersected({0, 0, W(), H()});
}
bool ReaderScreen::undoPillShown() const {
    return !footerVisible() && penControls() && undoShown_ && image_ && !error_ && !menus_ && !trimEditing_ && !areaArmed_ &&
           !zoomArmed_ && !noteArmed_ && !scribblePinArmed_ && !areaDrawing_ && !scribble_ && !editor_ && !note_ && !selecting_ &&
           !selection_ && !bar_ && !notePopup_ && !paletteOpen_ && !linkPopup_ && !endPrompt_ && !(result_ && result_->shown());
}

bool ReaderScreen::wantsKeyboard() const { return note_.has_value() || (editor_ && editor_->wantsKeyboard()); }

void ReaderScreen::readLibrary(Nav& nav) {
    if (preview_) return;  // not the library's: read-only, as setPreview made it
    const auto att = nav.library().attachment(row_.attachmentKey);
    const int64_t lib = att ? att->lib : row_.lib;
    readOnly_ = lib != kMyLibrary && !nav.library().libraryEditable(lib);
}

bool ReaderScreen::refuseReadOnly(Nav& nav, bool always) {
    if (!readOnly_) return false;
    if (always || !readOnlyTold_)
        nav.toast(previewCanSave() ? "Only text highlights can be saved in a preview."
                  : preview_       ? "A preview can't be marked: keep it in your library first."
                                   : std::string(kReadOnlyGroup) + ".");
    readOnlyTold_ = true;
    return true;
}

void ReaderScreen::onShow(Nav& nav) {
    notePicking_ = false;
    readLibrary(nav);
    const AppSettings appSet = loadSettings(nav.library(), nav.device());
    const bool wasHideFooter = hideFooterSetting_;
    fullscreenSetting_ = appSet.fullscreenReading;
    hideFooterSetting_ = appSet.hideFooter;
    if (worker_) {  // back from a pushed panel: the book stays open (its notes may have changed)
        if (layout_.pdfContrast != appSet.pdfContrast) {
            Layout next = layout_;
            next.pdfContrast = appSet.pdfContrast;
            applyLayout(next, nav);
        }
        if (hideFooterSetting_ != wasHideFooter) {
            layout_.height = 0;  // force re-layout even when fullscreenSetting_ guards small height dips
            onResize(nav);
        } else if (!fullscreenSetting_ && !menus_) {
            const Rect pa = activePageArea();
            if (layout_.width != pa.w || layout_.height != pa.h) onResize(nav);
        }
        refreshScribbleMeta(nav);
        sendAnnotations(nav, true);  // unchanged: the app's redraw is the only repaint
        if (scribble_) syncScribbleSystemInk(nav);
        return;
    }
    twoColumnsSetting_ = appSet.twoColumns;
    const std::string layoutStoreKey = preview_ ? (type_ == DocType::Epub ? std::string("preview:epub") : std::string{}) : row_.key;
    layout_ = loadLayout(nav.library(), layoutStoreKey, type_, twoColumnsSetting_, hideFooterSetting_);
    layout_.pdfContrast = appSet.pdfContrast;
    if (const std::string c = nav.device().get(kColourKey).value_or(""); !c.empty()) colour_ = c;
    {
        auto parseAction = [](const std::string& s, PenAction def) {
            if (s == "write") return PenAction::Write;
            if (s == "tap" || s == "select") return PenAction::Tap;
            if (s == "highlight") return PenAction::Highlight;
            if (s == "underline") return PenAction::Underline;
            return def;
        };
        penAction_ = parseAction(nav.device().get(kPenModeKey).value_or(""), PenAction::Write);
        penButtonAction_ = parseAction(nav.device().get(kPenButtonKey).value_or(""), PenAction::Tap);
    }
    if (const std::string c = nav.device().get(kInkColourKey).value_or(""); !c.empty()) inkColour_ = c;
    penOnKindle_ = nav.device().get(kPenOnKindleKey).value_or("") == "1";
    if (const std::string w = nav.device().get(kPenWidthKey).value_or(""); w == "0" || w == "2") penWidth_ = w[0] - '0';
    nav.setSystemInkWidth(inkWidthPx());
    DocPosition start;
    start.value = preview_ ? preview_->position : nav.library().readingLocation(row_.attachmentKey);
    // Zotero's reading position: where to open a book never read here, or a question if the
    // computer moved on since this Kindle last agreed with it.
    // Held (nothing sent) until it has been compared with the page the book opens on.
    std::string zoteroStart;
    // A web snapshot's isn't used: Zotero keeps it as a scroll percentage, which doesn't map onto pages.
    if (auto rp = web_ || preview_ ? std::nullopt : nav.library().readingPosition(row_.attachmentKey);
        rp && !rp->remote.empty() && (start.value.empty() || rp->local.empty() || rp->remoteNew)) {
        nav.library().holdRemotePosition(row_.attachmentKey);
        if (start.value.empty()) zoteroStart = rp->remote;
        placeAfterFirstPage_ = remoteValue_ = rp->remote;
        remoteVersion_ = rp->remoteVersion;
    }
    worker_ = makeWorker_();
    colorOn_ = nav.colorCaps().on;
    worker_->open(path_, type_, layout_, start, zoteroStart, colorOn_, colorBoostPct(std::getenv("ZK_COLOR_BOOST")));
    if (!preview_) marks_ = nav.library().bookmarks(row_.attachmentKey);
    sendBookmarks();
    if (openAt_) {
        turning_ = true;
        turnTarget_ = -1;
        worker_->showAnnotation(*openAt_);
        openAt_.reset();
    }
    refreshScribbleMeta(nav);
    sendAnnotations(nav, false);
}

void ReaderScreen::onTick(Nav& nav) {
    if (palmTap_ && nav.nowMs() >= palmTap_->dueMs) {  // the pen didn't come: a finger's tap
        runPalmTap(nav);
    } else if (palmTap_) {
        nav.wakeAt(palmTap_->dueMs);
    }
    if (scribble_) {
        scribble_->onTick(nav);
        syncScribbleSystemInk(nav);
    } else if (nav.systemInk()) {
        nav.setSystemInk(wantsSystemInk());
    }
    if (const bool undo = penControls() && canUndoInk(); undo != undoShown_) {  // Undo comes or goes
        undoShown_ = undo;
        if (!menus_ && !trimEditing_) {
            if (footerVisible()) nav.damage(footerArea(), Waveform::Ui);
            else nav.damage(undoPillRect(), undo ? Waveform::Ui : Waveform::Quality);
        }
    }
    if (!inkPending_.empty() && !inkDown_ && nav.nowMs() - inkLastMs_ >= kInkCommitMs) commitInk();
    if (!inkPending_.empty() && !inkDown_) nav.wakeAt(inkLastMs_ + kInkCommitMs);  // handwriting saved after a pause
    if (areaDrawing_ && (areaTo_.x != areaDrawnTo_.x || areaTo_.y != areaDrawnTo_.y)) {
        if (nav.nowMs() - areaLastDrawMs_ >= kAreaFrameMs) flushAreaMove(nav);
        else nav.wakeAt(areaLastDrawMs_ + kAreaFrameMs);
    }
    if (trimEditing_ && trimDrag_ != TrimHandle::None &&
        (trimX0_ != trimDrawnX0_ || trimY0_ != trimDrawnY0_ || trimX1_ != trimDrawnX1_ || trimY1_ != trimDrawnY1_)) {
        if (nav.nowMs() - trimLastDrawMs_ >= kAreaFrameMs) flushTrimMove(nav);
        else nav.wakeAt(trimLastDrawMs_ + kAreaFrameMs);
    }
    pumpEvents(nav, true);
    tickResult(nav);
}

void ReaderScreen::tickResult(Nav& nav) {
    if (!result_) return;
    const bool before = result_->shown();
    const PluginResult::Status st = result_->tick(nav);
    if (st == PluginResult::Status::Closed) {  // nothing to show: the selection stays as it was
        result_.reset();
        if (bar_ && bar_->working()) {
            bar_->setWorking(false);
            nav.damage(bar_->rect(), Waveform::Ui);
        }
    } else if (!before && result_->shown() && (selection_ || bar_)) {  // the pop-up replaces the selection
        dropSelection();
        nav.damage(activePageArea(), Waveform::Quality);
    }
}

void ReaderScreen::dropSelection() {
    if (result_ && !result_->shown()) {
        result_->stop();
        result_.reset();
    }
    selecting_ = selDragging_ = false;
    selection_.reset();
    selTouched_ = {};
    selAutoKind_.clear();
    bar_.reset();
    selTags_.clear();
    note_.reset();
    notePlace_.reset();
}

void ReaderScreen::pumpEvents(Nav& nav, bool visible) {
    if (!worker_) return;
    if (nav.colorCaps().on != colorOn_) {  // Display → Color: the pages again, in color or gray (the app redraws the rest)
        colorOn_ = !colorOn_;
        worker_->setColor(colorOn_, colorBoostPct(std::getenv("ZK_COLOR_BOOST")));
    }
    RenderEvent e;
    while (worker_->poll(e)) {
        switch (e.kind) {
            case RenderEvent::Kind::Opened:
                pageCount_ = e.pageCount;
                views_ = std::max(1, e.viewsPerPage);
                toc_ = e.toc;
                if (!openedSent_ && !preview_) {  // the book really opened (not again after a re-layout)
                    openedSent_ = true;
                    plugins::bookEvent(nav.plugins(), nav.library(), "bookOpened", row_.key, row_.attachmentKey);
                }
                break;
            case RenderEvent::Kind::Error:
                error_ = e.error;
                bookmarkArriving_ = false;  // no page arrives
                if (visible) nav.redrawAll(Waveform::Quality);
                break;
            case RenderEvent::Kind::SearchResults:
                if (searchListener_) searchListener_(e.requestId, e.hits);
                break;
            case RenderEvent::Kind::Selection:
                onSelection(e, nav);
                break;
            case RenderEvent::Kind::HitAnnotation:
                break;
            case RenderEvent::Kind::Link: {
                if (e.requestId != linkId_) break;
                linkId_ = 0;
                // The reader moved on since the tap: the answer is about a page that's gone.
                if (!e.link || e.page != page_ || turning_ || layoutPending_ || menus_ || editor_ || selecting_) break;
                if (e.link->kind == LinkInfo::Kind::Jump) {
                    followLink(*e.link);
                    break;
                }
                linkPopup_ = e.link;
                if (visible) nav.damage(linkPopupRect(), Waveform::Ui);
                break;
            }
            case RenderEvent::Kind::Placed: {
                if (e.requestId != placeId_) break;
                placeId_ = 0;
                const bool again = std::exchange(placingAgain_, false);  // after a re-layout: nothing to compare
                if (e.page < 0) {  // can't be placed here: nothing is sent until the reader reads on
                    if (!again) {
                        unplaced_ = true;
                    } else if (question_) {  // not in the new pages: no Go, the banner's place is gone with it
                        question_.reset();
                        unplaced_ = true;
                        if (visible && !menus_) nav.damage(positionBannerRect(), Waveform::Quality);
                    }
                    break;
                }
                remotePage_ = e.page / std::max(1, e.viewsPerPage);  // a PDF page, whatever the View
                const int pct = static_cast<int>(std::lround(e.progress * 100));
                const std::string text = (type_ == DocType::Pdf ? "Your computer is on page " + std::to_string(shownPage(e.page)) + "."
                                                                : "Your computer is at " + std::to_string(pct) + "%" +
                                                                      (e.chapter.empty() ? "" : " (" + e.chapter + ")") + ".") +
                                         "\nGo there?";
                if (again) {
                    if (question_ && question_->text != text) {  // the new pages' percentage and chapter
                        question_->text = text;
                        if (visible && !menus_) nav.damage(positionBannerRect(), Waveform::Ui);
                    }
                    // The re-layout's page named its start: on Zotero's page, Zotero's exact place it is.
                    if (remotePage_ == page_ / views_ && !web_ && !preview_)
                        nav.library().setLocalPosition(row_.attachmentKey, remoteValue_);
                    break;
                }
                if (remotePage_ == page_ / views_) {  // the page we're on: agreed, nothing to ask
                    nav.library().answerRemotePosition(row_.attachmentKey, true, remoteVersion_);
                    break;
                }
                question_ = PositionQuestion{text};
                if (visible) nav.damage(positionBannerRect(), Waveform::Ui);
                break;
            }
            case RenderEvent::Kind::Ink:
                onInk(e, nav);
                break;
            case RenderEvent::Kind::Area:
                onArea(e, nav);
                break;
            case RenderEvent::Kind::Words:  // the time left, counted after the page was shown
                if (e.page != page_ || turning_ || e.wordsLeftInChapter == wordsLeft_) break;
                {
                    const std::string before = footerLeft();
                    wordsLeft_ = e.wordsLeftInChapter;
                    if (visible && !menus_ && !trimEditing_ && footerVisible() && footerLeft() != before)
                        nav.damage(footerArea(), Waveform::Ui);
                }
                break;
            case RenderEvent::Kind::Page:
                onPageEvent(e, nav, visible);
                break;
        }
    }
    if (menus_ && visible) menus_->onTick(nav);
}

void ReaderScreen::onPageEvent(const RenderEvent& e, Nav& nav, bool visible) {
    const bool first = image_ == nullptr;
    const bool chapterChanged = !first && e.chapter != chapter_;
    const bool turned = turning_;
    // The re-layout's page (or a later one): one posted before it keeps the old numbering.
    const bool relaid = layoutPending_ && e.layoutId == layoutId_;
    if ((e.page != page_ || relaid) && (selecting_ || selection_ || editor_ || areaDrawing_ || note_)) {  // the page changed under them
        if (note_ || (editor_ && editor_->wantsKeyboard())) nav.keyboard().hide();
        editor_.reset();
        dropSelection();
    }
    if (e.page != page_) dropArea();
    // The same page again (new highlights, a bookmark, the time left): only what changed
    // is repainted, not the whole page twice over (a saved highlight was drawn already).
    const bool samePage = !first && !turned && !relaid && e.page == page_ && e.image == image_ &&
                          e.pageBox == pageBox_ && !chapterChanged;
    const std::vector<HighlightBox> highlightsBefore = samePage ? highlights_ : std::vector<HighlightBox>{};
    const std::string footerBefore = backLabel().value_or("") + '\x1f' + footerLeft() + '\x1f' + footerRight();
    const bool marksMoved = markPlaces_ != e.bookmarkPlaces;
    image_ = e.image;
    highlights_ = e.highlights;
    pageBox_ = e.pageBox;
    pageView_ = e.pageView;
    // Saved ink is drawn by the page once the page carries its annotation.
    inkSaved_.erase(std::remove_if(inkSaved_.begin(), inkSaved_.end(),
                                   [&](const SavedInk& s) {
                                       if (s.page != e.page) return true;
                                       for (const auto& b : e.highlights)
                                           if (b.annotationKey == s.key) return true;
                                       return false;
                                   }),
                    inkSaved_.end());
    areaSaved_.erase(std::remove_if(areaSaved_.begin(), areaSaved_.end(),
                                    [&](const SavedArea& s) {
                                        if (s.page != e.page) return true;
                                        for (const auto& b : e.highlights)
                                            if (b.annotationKey == s.key) return true;
                                        return false;
                                    }),
                     areaSaved_.end());
    page_ = e.page;
    pageCount_ = e.pageCount;
    views_ = std::max(1, e.viewsPerPage);
    chapter_ = e.chapter;
    progress_ = e.progress;
    wordsLeft_ = e.wordsLeftInChapter;
    position_ = e.position;
    if (turned && turnTarget_ >= 0 && e.page == turnTarget_)
        log(LogLevel::Debug, "turn to page %d: posted after %lld ms", e.page,
            static_cast<long long>(nav.nowMs() - turnAskedMs_));
    if (turnTarget_ < 0 || e.page == turnTarget_) {  // else posted before a later turn overtook it
        turning_ = false;
        turnTarget_ = -1;
    }
    if (relaid) {
        layoutPending_ = false;
        zoomResetPending_ = false;
        inkUndo_.clear();  // its page numbers are views of the old layout
        inkSaved_.clear();  // its screen coordinates belonged to the old layout
        areaSaved_.clear();
        if (trimEditing_ && trimWaitingPage_) {
            trimWaitingPage_ = false;
            if (trimSuggestOnLand_ && image_) {
                const TrimBox suggested = suggestTrimBox(*image_, pageBox_);
                trimX0_ = suggested.x0;
                trimY0_ = suggested.y0;
                trimX1_ = suggested.x1;
                trimY1_ = suggested.y1;
                trimSuggestOnLand_ = false;
            }
            trimDrawnX0_ = trimX0_;
            trimDrawnY0_ = trimY0_;
            trimDrawnX1_ = trimX1_;
            trimDrawnY1_ = trimY1_;
        }
    }
    if (preview_) {
        if (preview_->savePosition) preview_->savePosition(position_.value);
    } else {
        nav.library().saveReading(row_.key, row_.attachmentKey, position_.value, progress_);
    }
    markPlaces_ = e.bookmarkPlaces;
    links_ = e.links;
    if (turned) linkPopup_.reset();  // a pop-up belongs to the page it opened on
    if (e.landed && arriving_) {  // a jump landed; one onto the page it left needs no Back
        arriving_ = false;
        if (!back_.empty() && back_.back().page == page_) back_.pop_back();
    }
    // On Zotero's page, Zotero's exact place (not this page's start) stays the Kindle's.
    if (!e.zoteroPosition.empty() && !web_ && !preview_)
        nav.library().setLocalPosition(row_.attachmentKey,
                                       page_ / views_ == remotePage_ ? remoteValue_ : e.zoteroPosition);
    if (!placeAfterFirstPage_.empty()) {
        placeId_ = worker_->placeZotero(std::move(placeAfterFirstPage_));
        placeAfterFirstPage_.clear();
    }
    if (relaid && pendingGo_) {  // Go to page or the slider, asked while the pages were counted again
        const PendingGo go = *pendingGo_;
        pendingGo_.reset();
        // A PDF page stays that page (in its views now); a book's page, the same place in it.
        const int to = type_ == DocType::Pdf ? go.page / go.views * views_
                       : go.count > 1     ? static_cast<int>(std::lround(static_cast<double>(go.page) *
                                                                          std::max(0, pageCount_ - 1) / (go.count - 1)))
                                          : 0;
        turnTo(std::clamp(to, 0, std::max(0, pageCount_ - 1)));
    }
    if (bookmarkArriving_ && !turning_ && !layoutPending_ && !position_.value.empty()) {
        bookmarkArriving_ = false;
        if (!bookmarked()) toggleBookmark(nav);  // a tap made blind adds, never removes
    }
    if (!visible) return;
    Waveform w = Waveform::Quality;
    // A new chapter flashes in a book; a PDF's sections come too often for that.
    const bool chapterFlash = chapterChanged && type_ != DocType::Pdf;
    if (turned && (++turns_ % flashEvery_ == 0 || chapterFlash)) w = Waveform::Full;
    if (!turned && chapterChanged) w = Waveform::Full;
    if (menus_) {
        menus_->onPage(nav);
    } else if (trimEditing_) {
        nav.damage({0, 0, W(), H()}, Waveform::Quality);
    } else if (samePage) {
        for (const Rect& r : changedBoxes(highlightsBefore, highlights_))
            nav.damage(r.intersected(activePageArea()), Waveform::Quality);
        if (marksMoved) nav.damage(bookmarkRect(), Waveform::Quality);
        if (footerVisible() &&
            backLabel().value_or("") + '\x1f' + footerLeft() + '\x1f' + footerRight() != footerBefore)
            nav.damage(footerArea(), Waveform::Quality);
    } else {
        nav.damage(activePageArea(), w);
        if (footerVisible()) nav.damage(footerArea(), Waveform::Quality);
    }
}

void ReaderScreen::turn(int delta, Nav& nav) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    if (!worker_ || page_ < 0 || layoutPending_) return;  // old numbering until the new pages arrive
    linkId_ = 0;
    commitInk();
    // A turn while one is on its way goes on from the page it is going to.
    const int target = (turning_ && turnTarget_ >= 0 ? turnTarget_ : page_) + delta;
    if (delta > 0 && pageCount_ > 0 && target >= pageCount_ && !finishedSent_ && !preview_) {
        finishedSent_ = true;  // once a reading, however often the last page is swiped on
        plugins::bookEvent(nav.plugins(), nav.library(), "bookFinished", row_.key, row_.attachmentKey);
    }
    if (delta > 0 && pageCount_ > 0 && target >= pageCount_ && !endPrompt_ && !preview_ && !nav.library().isRead(row_.key)) {
        endPrompt_ = true;
        nav.damage(endPromptRect(), Waveform::Ui);
    }
    if (target < 0 || (pageCount_ > 0 && target >= pageCount_)) return;
    clearZoomForNavigation();
    scribbleSlice_ = (scribble_ && delta < 0) ? std::max(0, scribbleSlices() - 1) : 0;
    if (!back_.empty() && ++turnsSinceJump_ >= kBackTurns) back_.clear();  // read on: no way back
    // Reading on answers Zotero's position: the Kindle's place it is.
    // (Also while Zotero's position is still being placed, or can't be.)
    if (question_) {
        answerPosition(false, nav);
    } else if (!placingAgain_ && (unplaced_ || placeId_ || !placeAfterFirstPage_.empty())) {
        unplaced_ = false;
        placeId_ = 0;
        placeAfterFirstPage_.clear();
        nav.library().answerRemotePosition(row_.attachmentKey, false, remoteVersion_);
    }
    turning_ = true;
    turnTarget_ = target;
    turnAskedMs_ = nav.nowMs();
    worker_->show(target);
    // Instant UI-thread cache hit: display the pre-rendered page immediately without blocking
    // behind a background prefetch or word-count running on the worker thread.
    if (!layout_.hasZoom() && !layoutPending_) {
        if (auto cached = worker_->cachedPage(target, layoutId_)) onPageEvent(*cached, nav, true);
    }
}

void ReaderScreen::turnWithZoom(int delta, Nav& nav, float nx0, float ny0, float nx1, float ny1) {
    dropArea();
    if (!worker_ || page_ < 0) return;
    linkId_ = 0;
    commitInk();
    const int target = (turning_ && turnTarget_ >= 0 ? turnTarget_ : page_) + delta;
    if (delta > 0 && pageCount_ > 0 && target >= pageCount_ && !finishedSent_ && !preview_) {
        finishedSent_ = true;
        plugins::bookEvent(nav.plugins(), nav.library(), "bookFinished", row_.key, row_.attachmentKey);
    }
    if (delta > 0 && pageCount_ > 0 && target >= pageCount_ && !endPrompt_ && !preview_ && !nav.library().isRead(row_.key)) {
        endPrompt_ = true;
        nav.damage(endPromptRect(), Waveform::Ui);
    }
    if (target < 0 || (pageCount_ > 0 && target >= pageCount_)) return;
    if (linkPopup_) {
        nav.damage(linkPopupRect(), Waveform::Quality);
        linkPopup_.reset();
    }
    if (editor_) closeEditor(nav);
    if (selection_ || selecting_ || note_) closeSelection(nav);
    if (std::abs(layout_.zoomX0 - nx0) > 1e-5f || std::abs(layout_.zoomY0 - ny0) > 1e-5f ||
        std::abs(layout_.zoomX1 - nx1) > 1e-5f || std::abs(layout_.zoomY1 - ny1) > 1e-5f) {
        layout_.zoomX0 = nx0;
        layout_.zoomY0 = ny0;
        layout_.zoomX1 = nx1;
        layout_.zoomY1 = ny1;
        layoutPending_ = true;
        layoutId_ = worker_->setLayout(layout_, position_);
    }
    if (!back_.empty() && ++turnsSinceJump_ >= kBackTurns) back_.clear();
    if (question_) {
        answerPosition(false, nav);
    } else if (!placingAgain_ && (unplaced_ || placeId_ || !placeAfterFirstPage_.empty())) {
        unplaced_ = false;
        placeId_ = 0;
        placeAfterFirstPage_.clear();
        nav.library().answerRemotePosition(row_.attachmentKey, false, remoteVersion_);
    }
    turning_ = true;
    turnTarget_ = target;
    turnAskedMs_ = nav.nowMs();
    worker_->show(target);
}

void ReaderScreen::clearZoomForNavigation() {
    if (!layout_.hasZoom() || !worker_) return;
    layout_.clearZoom();
    layoutId_ = worker_->setLayout(layout_, position_);
}

void ReaderScreen::turnTo(int page) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    if (!worker_) return;
    if (layoutPending_) {  // counted in pages about to change: gone to once the new ones are counted
        pendingGo_ = PendingGo{page, pageCount_, views_};
        return;
    }
    commitInk();
    clearZoomForNavigation();
    linkId_ = 0;
    markJumpOrigin();
    turning_ = true;
    worker_->show(page);
}

void ReaderScreen::jumpTo(const DocPosition& pos) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    menus_.reset();  // we're not visible (a pushed screen called us); the next Page repaints all
    if (!worker_) return;
    commitInk();
    clearZoomForNavigation();
    linkId_ = 0;
    markJumpOrigin();
    turning_ = true;
    worker_->showPosition(pos);
}

void ReaderScreen::jumpToToc(const TocEntry& t) {
    dropArea();
    // A PDF TOC entry knows its exact column/slice view; its DocPosition only holds the PDF page.
    if (type_ != DocType::Pdf || t.page < 0 || (pageCount_ > 0 && t.page >= pageCount_)) return jumpTo(t.pos);
    menus_.reset();
    if (!worker_) return;
    commitInk();
    clearZoomForNavigation();
    linkId_ = 0;
    markJumpOrigin();
    turning_ = true;
    worker_->show(t.page);
}

void ReaderScreen::jumpToAnnotation(const AnnotationRecord& a) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    menus_.reset();
    if (!worker_) {
        openAt_ = a;  // opening from Notes: the worker starts in onShow
        return;
    }
    commitInk();
    clearZoomForNavigation();
    markJumpOrigin();
    turning_ = true;
    worker_->showAnnotation(a);
}

void ReaderScreen::onResize(Nav& nav) {
    if (menus_) menus_->onResize(nav);
    if (trimEditing_) {
        layout_ = trimSavedLayout_;
        trimEditing_ = trimWaitingPage_ = trimSuggestOnLand_ = false;
        trimDrag_ = TrimHandle::None;
    }
    const Rect pa = activePageArea();
    // In fullscreen mode, opening the reader menus brings back the Kindle system status bar
    // (shrinking window height while width stays unchanged); closing menus restores full height.
    // Keep the existing page layout/bitmap across this temporary menu chrome change (including a
    // delayed status-bar ConfigureNotify arriving right after menus close).
    if (worker_ && layout_.width == pa.w &&
        (menus_ || layout_.height == pa.h ||
         (fullscreenSetting_ && pa.h < layout_.height && layout_.height - pa.h <= 160))) {
        if (scribble_) syncScribbleSystemInk(nav);
        return;
    }
    commitInk();  // its points belong to the old layout
    linkPopup_.reset();  // its target is counted in the old layout's pages
    endPrompt_ = false;
    linkId_ = 0;
    layout_.clearZoom();
    fitLayout(layout_, type_, twoColumnsSetting_, hideFooterSetting_);
    closeSelection(nav);  // anchored to the old page; clears selection_, bar_, note_
    if (editor_) closeEditor(nav);
    cancelArea(nav);
    if (scribble_) syncScribbleSystemInk(nav);
    if (!worker_) return;
    layoutPending_ = true;
    for (auto& b : back_) b.page = -1;  // turned: pages are counted again
    turnTarget_ = -1;  // setLayout drops a turn on its way: the re-layout's page ends it
    placeRemoteAgain();
    layoutId_ = worker_->setLayout(layout_, position_);  // keeps the passage; works before the first page too
}

void ReaderScreen::placeRemoteAgain() {
    if (remoteValue_.empty() || !placeAfterFirstPage_.empty()) return;  // asked once the new pages show anyway
    if (placeId_) {  // its answer counts the old pages: ask again (as what it was, first or again)
        placeId_ = 0;
        placeAfterFirstPage_ = remoteValue_;
        return;
    }
    if (remotePage_ < 0) return;
    remotePage_ = -1;
    placingAgain_ = true;
    placeAfterFirstPage_ = remoteValue_;
}

void ReaderScreen::setTwoColumns(bool on, Nav& nav) {
    AppSettings s = loadSettings(nav.library(), nav.device());
    s.twoColumns = twoColumnsSetting_ = on ? 1 : 0;
    saveSettings(nav.library(), nav.device(), s);
    applyLayout(layout_, nav);
}

void ReaderScreen::applyLayout(const Layout& wanted, Nav& nav) {
    commitInk();
    if (linkPopup_ && !(wanted == layout_)) {  // its target is counted in the old layout's pages
        nav.damage(linkPopupRect(), Waveform::Quality);
        linkPopup_.reset();
    }
    linkId_ = 0;
    Layout l = wanted;
    if (l.trimMargins != layout_.trimMargins || l.trimX0 != layout_.trimX0 || l.trimY0 != layout_.trimY0 ||
        l.trimX1 != layout_.trimX1 || l.trimY1 != layout_.trimY1 || l.columnView != layout_.columnView ||
        l.width != layout_.width || l.height != layout_.height)
        l.clearZoom();
    const Rect pa = activePageArea();
    const int keepFullscreenH = (menus_ && fullscreenSetting_ && layout_.width == pa.w && pa.h < layout_.height &&
                                 layout_.height - pa.h <= 160)
                                    ? layout_.height
                                    : 0;
    fitLayout(l, type_, twoColumnsSetting_, hideFooterSetting_);  // the margin size in pixels, the columns
    if (keepFullscreenH > 0) l.height = keepFullscreenH;
    if (l == layout_ || !worker_ || !ready()) return;
    layoutPending_ = true;
    layout_ = l;
    turnTarget_ = -1;  // setLayout drops a turn on its way: the re-layout's page ends it
    for (auto& b : back_) b.page = -1;  // their pages are counted again: Back keeps the place, not the number
    placeRemoteAgain();
    // Persist layout for library books (per item) and reflowable previews like Gazette (shared font/size/margins).
    const std::string layoutStoreKey = preview_ ? (type_ == DocType::Epub ? std::string("preview:epub") : std::string{}) : row_.key;
    if (!layoutStoreKey.empty()) saveLayout(nav.library(), layoutStoreKey, l);
    layoutId_ = worker_->setLayout(l, position_);
}

void ReaderScreen::openMenus(Nav& nav) {
    linkId_ = 0;
    paletteOpen_ = false;
    palmTap_.reset();
    commitInk();  // leaving the book goes through the menus
    menus_ = std::make_unique<ReaderMenus>(*this, lipc_);
    menus_->open(nav);
}

bool ReaderScreen::dragsAtOnceFrom(Point at) const {
    return areaArmed_ || zoomArmed_ || (trimEditing_ && !trimWaitingPage_ && trimPreviewArea().contains(at)) ||
           (editor_ && editor_->commenting() && editor_->rect().contains(at)) ||
           (note_ && noteRect().contains(at)) ||
           (menus_ && menus_->dragsFrom(at)) || (scribble_ && !scribblePinArmed_ && scribble_->dragsAtOnceFrom(at));
}

void ReaderScreen::closeMenus(Nav& nav) {
    if (!menus_) return;
    menus_->close(nav);
    menus_.reset();
    if (!fullscreenSetting_ && worker_) {
        const Rect pa = activePageArea();
        if (layout_.width != pa.w || layout_.height != pa.h) onResize(nav);
    }
}

void ReaderScreen::savePreviewAndClose(Nav& nav) {
    if (!preview_) return;
    previewCloseAction_ = "save";
    nav.pop();
}

void ReaderScreen::requestPreviewClose(Nav& nav) {
    if (!preview_) {
        nav.pop();
        return;
    }
    const bool ask = preview_->saveMode == PreviewSaveMode::Prompt ||
                     (preview_->saveMode == PreviewSaveMode::Allow && !previewAnnotations_.empty());
    if (!ask) {
        nav.pop();
        return;
    }
    if (menus_) closeMenus(nav);
    const size_t n = previewAnnotations_.size();
    std::vector<std::string> lines;
    const std::string title = row_.title.empty() ? "this item" : "“" + row_.title + "”";
    lines.push_back("Save " + title + " to Zotero?");
    if (n > 0) {
        lines.push_back(std::to_string(n) + (n == 1 ? " highlight will be attached as a note." : " highlights will be attached as a note."));
    }
    const std::string saveLabel = n > 0 ? "Save (" + std::to_string(n) + ")" : "Save";
    previewClosePrompt_ = std::make_unique<PluginConfirm>("Preview", std::move(lines), saveLabel, "Discard");
    nav.damage(previewClosePrompt_->rect(), Waveform::Ui);
}

void ReaderScreen::onGesture(const Gesture& g, Nav& nav) {
    if (error_) {
        if (g.type == GestureType::Tap) nav.pop();  // "Back"
        return;
    }
    if (previewClosePrompt_) {
        if (g.type != GestureType::Tap) return;
        const Rect r = previewClosePrompt_->rect();
        if (const auto ans = previewClosePrompt_->onTap(g.pos)) {
            previewClosePrompt_.reset();
            previewCloseAction_ = *ans ? "save" : "discard";
            if (!*ans) previewAnnotations_.clear();
            nav.pop();
            return;
        }
        if (!r.contains(g.pos)) {  // tap outside: keep reading
            previewClosePrompt_.reset();
            nav.damage(r, Waveform::Quality);
        }
        return;
    }
    if (menus_) {
        menus_->onGesture(g, nav);
        return;
    }
    if (trimEditing_) {
        if (trimWaitingPage_) {
            if (g.type == GestureType::Tap && trimCancelRect().contains(g.pos)) cancelTrimEdit(nav);
            return;
        }
        switch (g.type) {
            case GestureType::DragStart:
                if (trimPreviewArea().contains(g.start)) beginTrimDrag(g.start, g.pos, nav);
                return;
            case GestureType::DragMove:
                if (trimDrag_ != TrimHandle::None) moveTrimDrag(g.pos, nav);
                return;
            case GestureType::DragEnd:
                if (trimDrag_ != TrimHandle::None) endTrimDrag(g.pos, nav);
                return;
            case GestureType::LongPressUp:
                if (trimDrag_ != TrimHandle::None) endTrimDrag(g.pos, nav);
                return;
            case GestureType::Tap: {
                if (trimDrag_ != TrimHandle::None) {
                    endTrimDrag(g.pos, nav);
                    return;
                }
                if (trimCancelRect().contains(g.pos)) return cancelTrimEdit(nav);
                if (trimApplyRect().contains(g.pos)) return applyTrimEdit(nav);
                if (trimAutoRect().contains(g.pos) && image_) {
                    const Rect before = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
                    const TrimBox s = suggestTrimBox(*image_, pageBox_);
                    trimX0_ = trimDrawnX0_ = s.x0;
                    trimY0_ = trimDrawnY0_ = s.y0;
                    trimX1_ = trimDrawnX1_ = s.x1;
                    trimY1_ = trimDrawnY1_ = s.y1;
                    damageTrimTransition(before, trimBoxScreenRect(), Waveform::Ui, nav);
                    return;
                }
                if (trimFullRect().contains(g.pos)) {
                    const Rect before = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
                    trimX0_ = trimDrawnX0_ = 0.0f;
                    trimY0_ = trimDrawnY0_ = 0.0f;
                    trimX1_ = trimDrawnX1_ = 1.0f;
                    trimY1_ = trimDrawnY1_ = 1.0f;
                    damageTrimTransition(before, trimBoxScreenRect(), Waveform::Ui, nav);
                    return;
                }
                return;
            }
            default:
                return;
        }
    }
    if (endPrompt_) {  // any gesture closes it; its button marks the book read
        const bool mark = g.type == GestureType::Tap && endPromptButtonRect().contains(g.pos);
        nav.damage(endPromptRect(), Waveform::Quality);  // the page under it, without ghosts
        endPrompt_ = false;
        if (mark) {
            nav.library().markRead(row_.key, true);
            plugins::itemMarked(nav.plugins(), nav.library(), row_.key, true);
            nav.sync().pushSoon();
            nav.toast("Marked as read.");
        }
        return;
    }
    if (result_ && result_->shown()) {  // the result pop-up takes every gesture until it is closed
        if (result_->onGesture(g, nav) == PluginResult::Status::Closed) result_.reset();
        return;
    }
    if (linkPopup_) {  // any gesture closes it; its button follows the link
        const LinkInfo info = *linkPopup_;
        const bool go = g.type == GestureType::Tap && linkButtonRect().contains(g.pos);
        nav.damage(linkPopupRect(), Waveform::Quality);  // the page under it, without ghosts
        linkPopup_.reset();
        if (go) followLink(info);
        return;
    }
    if (notePopup_) return onNotePopup(g, nav);
    if (scribblePinArmed_) {
        if (g.type != GestureType::Tap) return;
        if (areaCancelRect().contains(g.pos) || (scribble_ && scribble_->pinRect().contains(g.pos))) {
            scribblePinArmed_ = false;
            if (scribble_) scribble_->setPinArmed(false);
            nav.damage(areaBannerRect(), Waveform::Quality);
            if (scribble_) nav.damage(scribble_->barRect(), Waveform::Ui);
            syncScribbleSystemInk(nav);
            return;
        }
        if (ready() && activePageArea().contains(g.pos) && (!scribble_ || g.pos.y < scribble_->rect().y)) {
            placeScribblePin(g.pos, nav);
            return;
        }
        // Tapping inside the drawer cancels pin mode and passes through to the drawer.
        scribblePinArmed_ = false;
        if (scribble_) scribble_->setPinArmed(false);
        nav.damage(areaBannerRect(), Waveform::Quality);
    }
    if (scribble_) {
        const Rect vis{0, 0, W(), scribble_->rect().y};
        const bool isDrag = g.type == GestureType::DragStart || g.type == GestureType::DragMove ||
                            g.type == GestureType::DragEnd || g.type == GestureType::LongPressUp;
        // Swipes belong to whichever pane the finger started in (g.start), so a Swipe Up inside
        // the scratchpad that lifts above its top edge never scrolls the PDF paper, and a Swipe
        // Down in the PDF paper that lifts inside the scratchpad never scrolls the scratchpad.
        const bool inDrawer = scribble_->hasModal() ||
                              (g.type == GestureType::Swipe ? scribble_->rect().contains(g.start)
                               : isDrag                     ? (scribble_->rect().contains(g.start) || scribble_->rect().contains(g.pos))
                                                            : scribble_->rect().contains(g.pos));
        if (inDrawer) {
            const int pageBefore = scribble_->currentPage1Based();
            const bool expandedBefore = scribble_->expanded();
            const ScribbleDrawer::Result res = scribble_->onGesture(g, nav);
            if (res == ScribbleDrawer::Result::Closed) {
                closeScribble(nav);
                return;
            }
            if (res == ScribbleDrawer::Result::RequestGoToPage) {
                nav.push(std::make_unique<GoToPageScreen>(
                    scribble_->pageCount(), scribble_->currentPage1Based() - 1,
                    [this, n = &nav](int page0) {
                        if (!scribble_) return;
                        if (scribble_->goToPage(page0 + 1)) {
                            syncScribbleSystemInk(*n);
                            n->redrawAll(Waveform::Quality);
                        }
                    },
                    true, "Go to scratch page", false));
                return;
            }
            if (res == ScribbleDrawer::Result::RequestPin) {
                scribblePinArmed_ = scribble_->pinArmed();
                nav.damage(areaBannerRect(), scribblePinArmed_ ? Waveform::Ui : Waveform::Quality);
            }
            if (scribble_->expanded() != expandedBefore) {
                scribbleSlice_ = std::clamp(scribbleSlice_, 0, scribbleSlices() - 1);
            }
            if (scribble_->currentPage1Based() != pageBefore)
                nav.damage(vis, Waveform::Quality);
            syncScribbleSystemInk(nav);
            return;
        }
        // Paper visible above the drawer: discrete column-view style slices on swipe (Up/Down or
        // Left/Right), tap a scribble pin to jump, or tap anywhere else to close the drawer.
        const Point pagePos{g.pos.x, g.pos.y + scribblePanY()};
        if (g.type == GestureType::LongPress && ready()) {
            if (const HighlightBox* bn = noteNear(pagePos); bn && scribblePinPages_.count(bn->annotationKey)) {
                closeScribble(nav);
                openNoteAt(pagePos, nav, true);
                return;
            }
        }
        if (g.type == GestureType::Swipe && ready()) {
            const int n = scribbleSlices();
            const bool forward = (g.dir == Direction::Up || g.dir == Direction::Left);
            const bool backward = (g.dir == Direction::Down || g.dir == Direction::Right);
            if (forward) {
                if (scribbleSlice_ + 1 < n) {
                    ++scribbleSlice_;
                    nav.damage(vis, Waveform::Quality);
                } else {
                    turn(+1, nav);
                }
            } else if (backward) {
                if (scribbleSlice_ > 0) {
                    --scribbleSlice_;
                    nav.damage(vis, Waveform::Quality);
                } else {
                    turn(-1, nav);
                }
            }
            return;
        }
        if (g.type == GestureType::Tap) {
            if (ready()) {
                if (const HighlightBox* bn = noteNear(pagePos); bn && scribblePinPages_.count(bn->annotationKey)) {
                    openNoteAt(pagePos, nav);
                    return;
                }
            }
            closeScribble(nav);
        }
        return;
    }
    if (paletteOpen_) {
        const Rect bounds = paletteBounds();
        if (g.type == GestureType::Tap && bounds.contains(g.pos)) {
            const bool isPdf = type_ == DocType::Pdf;
            const int nAct = penActionCount(isPdf);
            for (int i = 0; i < nAct; ++i)
                if (palettePenModeRect(i).contains(g.pos)) {
                    setPenAction(penActionAt(isPdf, i), nav);
                    nav.damage(bounds, Waveform::Ui);
                    return;
                }
            for (int i = 0; i < nAct; ++i)
                if (paletteSideButtonRect(i).contains(g.pos)) {
                    setPenButtonAction(penActionAt(isPdf, i), nav);
                    nav.damage(bounds, Waveform::Ui);
                    return;
                }
            if (isPdf) {
                for (int i = 0; i < 3; ++i)
                    if (palettePenWidthRect(i).contains(g.pos)) {
                        setPenWidth(i, nav);
                        nav.damage(bounds, Waveform::Ui);
                        return;
                    }
            }
            for (int row = 0; row < (isPdf ? 2 : 1); ++row)
                for (int i = 0; i < (row ? 9 : 8); ++i)
                    if (paletteDotRect(row, i).contains(g.pos)) {
                        choosePaletteColour(row, i, nav);
                        paletteOpen_ = false;
                        nav.damage(bounds, Waveform::Quality);
                        nav.damage(footerArea(), Waveform::Ui);
                        return;
                    }
            return;  // tap on label/padding inside card: stay open
        }
        paletteOpen_ = false;
        nav.damage(bounds, Waveform::Quality);
        nav.damage(footerArea(), Waveform::Ui);
        return;
    }
    if (areaDrawing_ && !areaPen_) {  // a finger drawing an area
        switch (g.type) {
            case GestureType::DragStart:
            case GestureType::DragMove:
                return moveArea(g.pos, nav);
            case GestureType::DragEnd:
                return endArea(g.pos, nav);
            case GestureType::LongPressUp:
                return endArea(areaTo_, nav);
            default:
                areaDrawing_ = false;
                nav.damage(activePageArea(), Waveform::Quality);
                break;
        }
    }
    if (areaArmed_ || zoomArmed_) {  // Mark/Zoom area: the next drag draws one; Cancel ends it; nothing else meanwhile
        if (g.type == GestureType::Tap && areaCancelRect().contains(g.pos)) return cancelArea(nav);
        if (g.type == GestureType::DragStart && ready()) beginArea(g.start, g.pos, nav);
        return;
    }
    if (noteArmed_) {  // Add note: the next tap places it; Cancel ends it; nothing else meanwhile
        if (g.type != GestureType::Tap) return;
        if (areaCancelRect().contains(g.pos)) return cancelArea(nav);
        if (ready() && activePageArea().contains(g.pos)) placeNote(g.pos, nav);
        return;
    }
    if (g.type == GestureType::Tap && zoomResetHitRect().contains(g.pos) && !editor_ && !note_ && !selecting_ && !selection_) {
        if (zoomResetShown()) {
            resetZoom(nav);
            return;
        }
        if (zoomResetPending_) return;  // swallow double-tap while full-page restore is landing
    }
    const bool guarded = palmGuarded(g);
    const bool justWrote = guarded && lastPenMs_ >= 0 && nav.nowMs() - lastPenMs_ < kAfterPenMs;
    if (g.type == GestureType::Tap && !editor_ && !note_ && !selecting_ && !selection_ && ready()) {
        const int backLimitX = (penControls() || scribbleControls()) ? pageCounterRect().x - 10 : W() - kMargin - 260;
        const bool onBack = footerVisible() ? (backLabel() && backRect().contains(g.pos) && g.pos.x < backLimitX)
                                            : (backPillShown() && backPillHitRect().contains(g.pos));
        const bool onBookmark = !preview_ && bookmarkRect().contains(g.pos) && !(question_ && positionBannerRect().contains(g.pos));
        const bool onLink = !onBack && !onBookmark && !(question_ && positionBannerRect().contains(g.pos)) && linkNear(g.pos);
        if (onBack || onBookmark || onLink) {
            if (guarded) {
                if (justWrote) return;
                PalmTap pt;
                pt.back = onBack;
                pt.bookmark = onBookmark;
                if (onLink) pt.link = g.pos;
                return holdForPalm(nav, pt);
            }
            if (onBack) return back(nav);
            if (onBookmark) {
                // Mid-turn or re-laying out, the page under the corner is going: the one that arrives is marked.
                if (turning_ || layoutPending_) bookmarkArriving_ = true;
                else if (!position_.value.empty()) toggleBookmark(nav);
                return;
            }
            if (tapLink(g.pos, nav)) return;
        }
    }
    if (question_ && g.type == GestureType::Tap) {  // reading on (a page turn) is Stay: see turn()
        if (positionGoRect().contains(g.pos)) return answerPosition(true, nav);
        if (positionStayRect().contains(g.pos)) return answerPosition(false, nav);
        if (positionBannerRect().contains(g.pos)) return;
    }
    if (editor_) {
        if (editor_->commenting()) {
            if (g.type == GestureType::Tap || g.type == GestureType::DragStart || g.type == GestureType::DragMove ||
                g.type == GestureType::DragEnd) {
                if (editor_->onGesture(g, nav) == AnnotationEditor::Result::Closed) closeEditor(nav);
            }
            return;  // typing: swipes/long-presses keep it open
        }
        if (g.type == GestureType::Swipe && editor_->bar().rect().contains(g.start) && editor_->onSwipe(g.dir, nav)) return;
        if (g.type == GestureType::Tap && editor_->onTap(g.pos, nav) == AnnotationEditor::Result::Open) {
            if (editor_->takeChanged()) {
                refreshHighlights(nav);
                if (!previewCanSave()) nav.sync().pushSoon();
                if (editor_->key() == newAreaKey_ && editor_->bar().colour() != colour_) {  // as a new highlight's
                    colour_ = editor_->bar().colour();
                    nav.device().set(kColourKey, colour_);
                }
            }
            return;
        }
        closeEditor(nav);
        if (g.type == GestureType::Tap) return;
    }
    if (note_) {  // typing a note: Cancel discards; Save or tap elsewhere saves (empty: discards)
        const Rect n = noteRect();
        if (g.type == GestureType::Tap) {
            if (noteCancelRect(n).contains(g.pos)) return closeSelection(nav);
            if (noteSaveRect(n).contains(g.pos) || !n.contains(g.pos)) {
                const std::string text = note_->text();
                if (notePlace_) return saveNote(text, nav);
                if (text.find_first_not_of(" \t\n") == std::string::npos) return closeSelection(nav);
                return saveSelection("highlight", text, nav);
            }
        }
        const Rect text{n.x + 30, n.y + 84, n.w - 60, 110};
        const Rect hit{n.x + 16, n.y + 72, n.w - 32, n.h - 100};
        handleMultiLineEditGesture(*note_, g, {kSerif, 9, 400, false, kInk}, text, 2, hit, n, nav);
        return;
    }
    if (selecting_ || selection_) {
        switch (g.type) {
            case GestureType::DragStart:
                selDragging_ = true;
                if (bar_) {
                    nav.damage(bar_->rect(), Waveform::Ui);
                    bar_.reset();
                }
                requestSelection(g.pos);
                return;
            case GestureType::DragMove:
                requestSelection(g.pos);
                return;
            case GestureType::DragEnd:
                selDragging_ = false;
                selReleased_ = true;
                requestSelection(g.pos);
                return;
            case GestureType::LongPressUp:
                selReleased_ = true;
                if (selection_ && !bar_) showBar(nav);
                return;
            case GestureType::Tap:
                if (bar_ && bar_->rect().contains(g.pos)) onBarTap(g.pos, nav);
                else closeSelection(nav);
                return;
            case GestureType::LongPress:
                closeSelection(nav);
                break;  // and select anew below
            case GestureType::Swipe:
                closeSelection(nav);
                return;
        }
    }
    if (g.type == GestureType::LongPress) {
        // The hand resting between strokes. One resting before the pen came selects, and the pen
        // coming drops it (onPen).
        if (justWrote) return;
        if (ready() && activePageArea().contains(g.pos)) {
            if (const HighlightBox* bn = noteNear(g.pos); bn && scribblePinPages_.count(bn->annotationKey)) {
                openNoteAt(g.pos, nav, true);
                return;
            }
            startSelection(g.pos, nav);
            fingerSelecting_ = guarded;
        }
        return;
    }
    if (g.type == GestureType::Swipe) {
        if (justWrote) return;  // the hand moving between strokes
        if (isZoomed() && ready()) {
            if (guarded) {
                PalmTap pt;
                pt.zoomPan = g.dir;
                return holdForPalm(nav, pt);
            }
            panZoom(g.dir, nav);
            return;
        }
        const bool verticalTurns = type_ == DocType::Pdf && layout_.columnView;
        const int delta = (g.dir == Direction::Left || (verticalTurns && g.dir == Direction::Up))    ? +1
                        : (g.dir == Direction::Right || (verticalTurns && g.dir == Direction::Down)) ? -1
                                                                                                     : 0;
        if (delta != 0 && guarded) {
            PalmTap pt;
            pt.delta = delta;
            return holdForPalm(nav, pt);  // a palm sliding to rest
        }
        if (delta != 0) turn(delta, nav);
        return;
    }
    if (g.type != GestureType::Tap) return;
    const bool onChip = footerVisible() && penControls() && ready() && colourChipRect().contains(g.pos);
    const bool onUndo = footerVisible() ? (penControls() && ready() && undoShown_ && undoRect().contains(g.pos))
                                        : (undoPillShown() && undoPillHitRect().contains(g.pos));
    const bool onScratch = footerVisible() && scribbleControls() && ready() && scratchRect().contains(g.pos);
    const bool onPage = footerVisible() && ready() && shownPageCount() > 1 && pageCounterRect().contains(g.pos);
    if (onChip || onUndo || onScratch || onPage) {
        // A palm settles where these are too (bottom right): a finger's tap waits for the pen like a
        // turn's, even right after writing (that's when Undo is wanted).
        if (guarded) {
            PalmTap pt;
            pt.undos = onUndo ? 1 : 0;
            pt.chip = onChip;
            pt.scratch = onScratch;
            pt.goToPage = onPage;
            return holdForPalm(nav, pt);
        }
        if (onScratch) {
            openScribble(nav, 0);
            return;
        }
        if (onPage) {
            openGoToPage(nav);
            return;
        }
        if (onUndo) return undoInk(nav);
        paletteOpen_ = true;
        nav.damage(paletteBounds(), Waveform::Ui);
        return;
    }
    // A highlight anywhere opens its editor (Pavel); otherwise the outer 30% turns, the middle opens
    // the menus. Where the palm may be, each waits for the pen (onTick), as a page turn does: a
    // hand settling to write must not open a highlight or the menus, which take the pen too.
    const int delta = isZoomed() ? 0 : g.pos.x > W() * 7 / 10 ? +1 : g.pos.x < W() * 3 / 10 ? -1 : 0;
    if (guarded) {
        if (justWrote) return;
        if (ready() && annotationNear(g.pos)) {
            PalmTap pt;
            pt.edit = g.pos;
            return holdForPalm(nav, pt);
        }
        if (delta == 0 && !ready()) return;
        PalmTap pt;
        pt.delta = delta;
        pt.menus = delta == 0;
        return holdForPalm(nav, pt);
    }
    if (ready() && editAt(g.pos, nav)) return;
    if (delta != 0) turn(delta, nav);
    else if (ready()) openMenus(nav);  // not before the first page
}

void ReaderScreen::holdForPalm(Nav& nav, const PalmTap& add) {
    if (!palmTap_) palmTap_ = PalmTap{};
    palmTap_->delta += add.delta;
    palmTap_->undos += add.undos;
    palmTap_->chip |= add.chip;
    palmTap_->scratch |= add.scratch;
    palmTap_->goToPage |= add.goToPage;
    palmTap_->back |= add.back;
    palmTap_->bookmark |= add.bookmark;
    palmTap_->menus |= add.menus;
    if (add.link) palmTap_->link = add.link;
    if (add.edit) palmTap_->edit = add.edit;
    if (add.zoomPan != Direction::None) palmTap_->zoomPan = add.zoomPan;
    palmTap_->dueMs = nav.nowMs() + kPalmTurnWaitMs;
    nav.wakeAt(palmTap_->dueMs);
}

// The held taps, now that the pen didn't come; dropped if something opened meanwhile (menus, an
// editor, a pop-up), which the taps would act behind.
void ReaderScreen::runPalmTap(Nav& nav) {
    const PalmTap t = *palmTap_;
    palmTap_.reset();
    if (menus_ || editor_ || selection_ || selecting_ || linkPopup_ || notePopup_ || note_ || endPrompt_ || paletteOpen_ ||
        areaArmed_ || zoomArmed_ || noteArmed_ || scribble_ || !ready())
        return;
    for (int i = 0; i < t.undos; ++i) undoInk(nav);
    if (t.scratch) {
        openScribble(nav, 0);
        return;
    }
    if (t.goToPage) {
        openGoToPage(nav);
        return;
    }
    if (t.chip) {
        paletteOpen_ = true;
        nav.damage(paletteBounds(), Waveform::Ui);
        return;
    }
    if (t.back && backLabel()) return back(nav);
    if (t.bookmark && !preview_) {
        if (turning_ || layoutPending_) bookmarkArriving_ = true;
        else if (!position_.value.empty()) toggleBookmark(nav);
        return;
    }
    if (t.link && tapLink(*t.link, nav)) return;
    if (t.edit && editAt(*t.edit, nav)) return;
    if (t.zoomPan != Direction::None && isZoomed()) {
        panZoom(t.zoomPan, nav);
        return;
    }
    if (t.menus) return openMenus(nav);
    // Quick taps add up, but not past the last page (one more there: the end of the book) or the first.
    const int from = turning_ && turnTarget_ >= 0 ? turnTarget_ : page_;
    int delta = t.delta;
    if (delta > 0) delta = std::min(delta, std::max(1, pageCount_ - 1 - from));
    if (delta < 0) delta = std::max(delta, -std::max(1, from));
    if (delta != 0) turn(delta, nav);
}

// --- Pen controls: the colour chip, its palette, Undo -------------------------------------------

bool ReaderScreen::penControls() const {
    return (type_ == DocType::Pdf || type_ == DocType::Epub) && penOnKindle_ && !readOnly_ && !web_ && !preview_ && image_ && !error_;
}
bool ReaderScreen::scribbleControls() const {
    return type_ == DocType::Pdf && !readOnly_ && !web_ && !preview_ && image_ && !error_ &&
           (penOnKindle_ || scribblePageCount_ > 0 || metrics().width >= 1800);
}
Rect ReaderScreen::scratchRect() const { return {W() - kMargin - 176, H() - kFooterH, 176, kFooterH}; }
Rect ReaderScreen::colourChipRect() const {
    const int w = type_ == DocType::Pdf ? 90 : 50;
    const int right = scribbleControls() ? scratchRect().x - 16 : W() - kMargin;
    return {right - w, H() - kFooterH, w, kFooterH};
}
Rect ReaderScreen::undoRect() const { return {colourChipRect().x - 150, H() - kFooterH, 140, kFooterH}; }
Rect ReaderScreen::pageCounterRect() const {
    const bool hasTools = penControls() || scribbleControls();
    if (!hasTools) {
        const int w = type_ == DocType::Pdf ? 260 : 120;
        return {W() - kMargin - w, H() - kFooterH, w, kFooterH};
    }
    const int w = type_ == DocType::Pdf ? 200 : 120;
    const int toolsLeft = penControls() ? (undoShown_ ? undoRect().x : colourChipRect().x) : scratchRect().x;
    const int x = std::min((W() - w) / 2, toolsLeft - 24 - w);
    return {std::max(kMargin, x), H() - kFooterH, w, kFooterH};
}
int ReaderScreen::maxScribblePanY() const {
    if (!scribble_ || !image_) return 0;
    const int contentH = std::min(activePageArea().h, image_->height);
    return std::max(0, contentH - scribble_->rect().y);
}
int ReaderScreen::scribbleSlices() const {
    if (!scribble_ || !image_) return 1;
    const int visH = scribble_->rect().y;
    const int maxPan = maxScribblePanY();
    if (visH <= 0 || maxPan <= 0) return 1;
    const int stride = std::max(1, visH * 4 / 5);
    return 1 + (maxPan + stride - 1) / stride;
}
int ReaderScreen::scribblePanY() const {
    const int n = scribbleSlices();
    if (n <= 1) return 0;
    const int i = std::clamp(scribbleSlice_, 0, n - 1);
    return (maxScribblePanY() * i) / (n - 1);
}

namespace {
struct FooterPenLayout {
    Rect bounds;
    int padX = 30;
    int labelW = 190;
    int rowH = 68;
    int dotRowH = 104;
    int dotR = 25;
    int kickerH = 26;
    int actionsKickerY = 0;
    int penModeY = 0;
    int sideBtnY = 0;
    int divY = 0;
    int styleKickerY = 0;
    int hlDotsY = 0;
    int penWidthY = 0;
    int inkDotsY = 0;
};

FooterPenLayout footerPenLayout(bool isPdf) {
    FooterPenLayout l;
    const int w = std::min(W() - 2 * kMargin, 1116);
    l.padX = 24;
    l.labelW = 200;
    const int gap = 10;
    int y = 20;
    l.actionsKickerY = y;
    y += l.kickerH + 6;
    l.penModeY = y;
    y += l.rowH + gap;
    l.sideBtnY = y;
    y += l.rowH + 10;
    l.divY = y;
    y += 12;
    l.styleKickerY = y;
    y += l.kickerH + 6;
    l.hlDotsY = y;
    y += l.dotRowH;
    if (isPdf) {
        y += gap;
        l.penWidthY = y;
        y += l.rowH + gap;
        l.inkDotsY = y;
        y += l.dotRowH;
    }
    const int totalH = y + 18;
    const int x = W() - kMargin - w;
    const int top = H() - kFooterH - 10 - totalH;
    l.bounds = {x, top, w, totalH};
    l.actionsKickerY += top;
    l.penModeY += top;
    l.sideBtnY += top;
    l.divY += top;
    l.styleKickerY += top;
    l.hlDotsY += top;
    l.penWidthY += top;
    l.inkDotsY += top;
    return l;
}

Rect footerDotAt(const FooterPenLayout& l, int row, int i) {
    const int left = l.bounds.x + l.padX + l.labelW + 6;
    const int cellW = (l.bounds.x + l.bounds.w - l.padX - left) / 9;
    return {left + i * cellW, row ? l.inkDotsY : l.hlDotsY, cellW, l.dotRowH};
}

Rect footerButtonAt(const FooterPenLayout& l, int y, int count, int i) {
    const int left = l.bounds.x + l.padX + l.labelW + 14;
    const int w = (l.bounds.x + l.bounds.w - l.padX - left) / count;
    return {left + i * w, y, w - 12, l.rowH};
}
}  // namespace

Rect ReaderScreen::paletteRect() { return footerPenLayout(true).bounds; }
Rect ReaderScreen::paletteDot(int row, int i) { return footerDotAt(footerPenLayout(true), row, i); }
Rect ReaderScreen::paletteBounds() const { return footerPenLayout(type_ == DocType::Pdf).bounds; }
Rect ReaderScreen::paletteDotRect(int row, int i) const {
    if (row > 0 && type_ != DocType::Pdf) return {};
    return footerDotAt(footerPenLayout(type_ == DocType::Pdf), row, i);
}
Rect ReaderScreen::palettePenModeRect(int i) const {
    const bool isPdf = type_ == DocType::Pdf;
    const int n = penActionCount(isPdf);
    if (i < 0 || i >= n) return {};
    const FooterPenLayout l = footerPenLayout(isPdf);
    return footerButtonAt(l, l.penModeY, n, i);
}
Rect ReaderScreen::paletteSideButtonRect(int i) const {
    const bool isPdf = type_ == DocType::Pdf;
    const int n = penActionCount(isPdf);
    if (i < 0 || i >= n) return {};
    const FooterPenLayout l = footerPenLayout(isPdf);
    return footerButtonAt(l, l.sideBtnY, n, i);
}
Rect ReaderScreen::palettePenWidthRect(int i) const {
    if (type_ != DocType::Pdf) return {};
    const FooterPenLayout l = footerPenLayout(true);
    return footerButtonAt(l, l.penWidthY, 3, i);
}
Rect ReaderScreen::noteCancelRect(Rect box) { return {box.x + box.w - 30 - 150 - 16 - 160, box.y + 14, 160, 56}; }
Rect ReaderScreen::noteSaveRect(Rect box) { return {box.x + box.w - 30 - 150, box.y + 14, 150, 56}; }

std::optional<uint32_t> ReaderScreen::inkRgb(const std::string& colour) const {
    if (!colorOn_ || colour == "#000000") return std::nullopt;
    return zoteroRgb(colour);
}

void ReaderScreen::choosePaletteColour(int row, int i, Nav& nav) {
    if (row == 0) {
        colour_ = zoteroColours()[i].hex;
        nav.device().set(kColourKey, colour_);
        return;
    }
    const std::string hex = i == 0 ? "#000000" : zoteroColours()[i - 1].hex;
    if (hex == inkColour_) return;
    commitInk();  // the strokes so far keep their colour: one annotation, one colour
    inkColour_ = hex;
    nav.device().set(kInkColourKey, inkColour_);
}

bool ReaderScreen::canUndoInk() const {
    if (inkPage_ == page_ && !inkPending_.empty()) return true;
    for (const auto& [id, s] : inkSent_)
        if (s.page == page_ && !s.paths.empty()) return true;
    for (const auto& u : inkUndo_)
        if (u.page == page_) return true;
    return false;
}

// The last stroke written on this page goes: not saved yet, being placed, or from the ink
// annotation it became (rewritten without it, deleted when it was the last, as the eraser does).
void ReaderScreen::undoInk(Nav& nav) {
    Rect gone;
    int pad = inkWidthPx();
    auto takePts = [&](std::vector<std::vector<Point>>& paths) {
        for (const Point& q : paths.back()) gone = gone.united({q.x, q.y, 1, 1});
        paths.pop_back();
    };
    auto takeVec = [&](std::vector<std::vector<StrokeVec2>>& paths) {
        for (const StrokeVec2& q : paths.back())
            gone = gone.united({static_cast<int>(std::floor(q.x)), static_cast<int>(std::floor(q.y)), 2, 2});
        paths.pop_back();
    };
    // The newest group on this page: being written, being placed, or saved (by when it was written).
    SentInk* sent = nullptr;
    for (auto& [id, s] : inkSent_)
        if (s.page == page_ && !s.paths.empty() && (!sent || s.seq > sent->seq)) sent = &s;
    uint64_t savedSeq = 0;
    for (const auto& u : inkUndo_)
        if (u.page == page_) savedSeq = std::max(savedSeq, u.seq);
    if (inkPage_ == page_ && !inkPending_.empty()) {
        takeVec(inkPending_);
    } else if (sent && sent->seq >= savedSeq) {
        takeVec(sent->paths);
        sent->erased = true;  // placed again without it (or not saved at all, if none is left)
    } else {
        while (!inkUndo_.empty()) {
            auto it = std::max_element(inkUndo_.begin(), inkUndo_.end(), [&](const UndoInk& a, const UndoInk& b) {
                return (a.page == page_ ? a.seq + 1 : 0) < (b.page == page_ ? b.seq + 1 : 0);
            });
            if (it == inkUndo_.end() || it->page != page_) break;
            const UndoInk entry = *it;
            const std::string key = entry.key;
            inkUndo_.erase(it);
            auto rec = nav.library().annotation(key);
            if (!rec || rec->deletedHere || !nav.library().annotationEditable(*rec)) continue;  // gone meanwhile
            nlohmann::json pos = nlohmann::json::parse(rec->position, nullptr, false);
            if (pos.is_discarded() || !pos.contains("paths") || pos["paths"].empty()) continue;
            const size_t strokes = pos["paths"].size();
            if (strokes == 1 && (!rec->comment.empty() || !rec->tags.empty())) {
                inkUndo_.push_back(entry);  // stays undoable once they're gone
                nav.toast("This handwriting has a comment or tags: delete it in Notes.");
                return;
            }
            if (strokes > 1) {
                pos["paths"].erase(strokes - 1);
                rec->position = pos.dump();
                if (!nav.library().editAnnotation(*rec)) return;
                inkUndo_.push_back(entry);  // its earlier strokes can go next
                plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", key);
            } else {
                const bool told = nav.plugins().listening();
                const plugins::AnnotationRef ref = told ? plugins::annotationRef(nav.library(), *rec) : plugins::AnnotationRef{};
                if (!nav.library().deleteAnnotation(key)) return;
                if (told) plugins::annotationDeleted(nav.plugins(), ref);
            }
            // Shown at once: the stroke off the page's drawing and off the strokes kept since saving.
            for (auto& b : highlights_)
                if (b.annotationKey == key && b.paths.size() == strokes) {
                    pad = std::max(pad, b.strokePx);
                    takePts(b.paths);
                    if (b.smoothPaths.size() == strokes) b.smoothPaths.pop_back();
                }
            for (auto& s : inkSaved_)
                if (s.key == key && s.paths.size() == strokes) takeVec(s.paths);
            highlights_.erase(std::remove_if(highlights_.begin(), highlights_.end(),
                                             [](const HighlightBox& b) { return b.kind == HighlightBox::Kind::Ink && b.paths.empty(); }),
                              highlights_.end());
            nav.sync().pushSoon();
            refreshHighlights(nav);
            break;
        }
    }
    if (!gone.empty()) nav.damage(Rect{gone.x - pad - 4, gone.y - pad - 4, gone.w + 2 * pad + 8, gone.h + 2 * pad + 8}.intersected(activePageArea()), Waveform::Quality);
}

// A finger's touch on a PDF page taking handwriting, on a Kindle with a pen: maybe the palm.
bool ReaderScreen::palmGuarded(const Gesture& g) const {
    return type_ == DocType::Pdf && penAction_ == PenAction::Write && penOnKindle_ && !readOnly_ && g.finger >= 0 &&
           g.finger != kPenFinger;
}

void ReaderScreen::onKey(const KeyEvent& k, Nav& nav) {
    if (trimEditing_) {
        if (k.code == KeyEvent::Code::Escape) cancelTrimEdit(nav);
        else if (k.code == KeyEvent::Code::Return && !trimWaitingPage_) applyTrimEdit(nav);
        return;
    }
    if (editor_) {
        if (editor_->onKey(k, nav) == AnnotationEditor::Result::Closed) closeEditor(nav);
        return;
    }
    if (note_) {
        if (k.code == KeyEvent::Code::Escape) return closeSelection(nav);
        note_->apply(k);
        if (note_->submitted()) {
            if (notePlace_) return saveNote(note_->text(), nav);
            return saveSelection("highlight", note_->text(), nav);
        }
        nav.damage(noteRect(), Waveform::Fast);
        return;
    }
    if (menus_) menus_->onKey(k, nav);
}

// On a box first; else the nearest box within a fingertip (thin PDF lines are hard to hit).
// An area is hit near its frame (inside or out), not in its middle, which stays the page's
// (menus, turns, links, highlights under it); a small area anywhere inside. Nearest wins.
// Notes are noteNear's. Empty: none.
std::string ReaderScreen::highlightKeyAt(Point p) const {
    constexpr int kSlack = 30;
    std::string key;
    int best = 1 << 30;
    for (auto it = highlights_.rbegin(); it != highlights_.rend(); ++it) {
        const Rect& r = it->rect;
        const int dx = std::max({r.x - p.x, 0, p.x - (r.x + r.w - 1)});
        const int dy = std::max({r.y - p.y, 0, p.y - (r.y + r.h - 1)});
        int d = std::max(dx, dy);  // 0 inside
        int reach = kSlack;
        if (it->kind == HighlightBox::Kind::Note) continue;  // openNoteAt's
        if (it->kind == HighlightBox::Kind::Ink) {
            if (d > kSlack) continue;  // outside expanded bounding box
            double bestSq = 1e18;
            for (const auto& path : it->paths) {
                if (path.empty()) continue;
                if (path.size() == 1) bestSq = std::min(bestSq, distSq(p, path[0], path[0]));
                for (size_t i = 0; i + 1 < path.size(); ++i) bestSq = std::min(bestSq, distSq(p, path[i], path[i + 1]));
            }
            d = static_cast<int>(std::sqrt(bestSq));
            reach = std::max(kSlack, it->strokePx / 2 + 24);
        } else if (it->kind == HighlightBox::Kind::Image) {
            reach = kAreaFramePx;
            const bool small = r.w < kSmallAreaPx || r.h < kSmallAreaPx;
            if (d == 0 && !small)  // inside: how far from the frame
                d = std::min({p.x - r.x, r.x + r.w - 1 - p.x, p.y - r.y, r.y + r.h - 1 - p.y});
        }
        if (d <= reach && d < best) {
            best = d;
            key = it->annotationKey;
        }
    }
    return key;
}

// An annotation a tap here would open (a note's pop-up, a highlight's editor).
bool ReaderScreen::annotationNear(Point p) const { return noteNear(p) || !highlightKeyAt(p).empty(); }

bool ReaderScreen::editAt(Point p, Nav& nav) {
    if (openNoteAt(p, nav)) return true;
    const std::string key = highlightKeyAt(p);
    if (key.empty()) return false;
    if (previewCanSave()) {
        auto it = std::find_if(previewAnnotations_.begin(), previewAnnotations_.end(),
                               [&](const AnnotationRecord& r) { return r.key == key; });
        if (it == previewAnnotations_.end()) return false;
        Rect anchor;
        for (const auto& h : highlights_)
            if (h.annotationKey == key) anchor = anchor.united(h.rect);
        linkId_ = 0;
        AnnotationEditor::Store store;
        store.edit = [this](const AnnotationRecord& updated) {
            for (auto& r : previewAnnotations_)
                if (r.key == updated.key) r = updated;
        };
        store.remove = [this](const std::string& k) {
            previewAnnotations_.erase(
                std::remove_if(previewAnnotations_.begin(), previewAnnotations_.end(),
                               [&](const AnnotationRecord& r) { return r.key == k; }),
                previewAnnotations_.end());
        };
        editor_ = std::make_unique<AnnotationEditor>(*it, anchor, recentChips(nav.library(), it->tags), "", std::move(store));
        nav.damage(editor_->rect(), Waveform::Ui);
        return true;
    }
    auto a = nav.library().annotation(key);
    if (!a) return false;
    Rect anchor;
    for (const auto& h : highlights_)
        if (h.annotationKey == key) anchor = anchor.united(h.rect);
    linkId_ = 0;
    editor_ = std::make_unique<AnnotationEditor>(*a, anchor, recentChips(nav.library(), a->tags), annotationReadOnly(nav.library(), *a));
    nav.damage(editor_->rect(), Waveform::Ui);
    if (a->type == "image")  // its frame turns to ink while selected
        for (const Rect& r : frameEdges(anchor, 3)) nav.damage(r.intersected(activePageArea()), Waveform::Ui);
    return true;
}

void ReaderScreen::closeEditor(Nav& nav) {
    if (!editor_) return;
    const Rect cardRect = editor_->rect();
    const std::string key = editor_->key();
    const bool isImage = editor_->annotation().type == "image";
    const bool changed = editor_->takeChanged();
    bool deleted = false;
    if (changed) {
        if (previewCanSave()) {
            deleted = std::none_of(previewAnnotations_.begin(), previewAnnotations_.end(),
                                   [&](const AnnotationRecord& r) { return r.key == key; });
        } else {
            auto now = nav.library().annotation(key);
            deleted = !now || now->deletedHere;
        }
        refreshHighlights(nav);
        if (!previewCanSave()) nav.sync().pushSoon();
    }
    editor_.reset();
    newAreaKey_.clear();
    if (deleted) {
        nav.damage(activePageArea(), Waveform::Quality);
    } else {
        nav.damage(cardRect.intersected({0, 0, W(), H()}), Waveform::Quality);
        if (isImage) {
            Rect anchor;
            for (const auto& h : highlights_)
                if (h.annotationKey == key) anchor = anchor.united(h.rect);
            if (!anchor.empty())
                for (const Rect& r : frameEdges(anchor, 3)) nav.damage(r.intersected(activePageArea()), Waveform::Ui);
        }
    }
}

void ReaderScreen::refreshHighlights(Nav& nav) { sendAnnotations(nav, false); }

// What the page shows of this book's annotations, as one string: a sync that changed nothing of
// them leaves the page alone (no repaint after every background sync).
void ReaderScreen::sendAnnotations(Nav& nav, bool onlyIfChanged) {
    if (!worker_) return;
    std::vector<AnnotationRecord> anns = previewCanSave() ? previewAnnotations_ : pageAnnotations(nav.library(), row_.attachmentKey);
    scribblePinPages_.clear();
    scribblePinsByPage_.clear();
    for (const auto& a : anns) {
        if (a.type != "note") continue;
        if (auto ref = parseScribblePinComment(a.comment)) {
            if (scribbleAttKey_.empty()) scribbleAttKey_ = ref->attachmentKey;
            if (ref->attachmentKey == scribbleAttKey_) {
                scribblePinPages_[a.key] = ref->page;
                const std::string lbl = a.pageLabel.empty() ? "?" : a.pageLabel;
                auto& vec = scribblePinsByPage_[ref->page];
                if (std::find(vec.begin(), vec.end(), lbl) == vec.end()) vec.push_back(lbl);
            }
        }
    }
    std::string shown;
    for (const auto& a : anns)
        shown += a.key + '\x1f' + a.type + '\x1f' + a.color + '\x1f' + a.comment + '\x1f' + a.position + '\x1e';
    if (onlyIfChanged && shown == shownAnnotations_) return;
    shownAnnotations_ = std::move(shown);
    worker_->highlightsFor(std::move(anns));
}

void ReaderScreen::startSelection(Point at, Nav&) {
    if (!worker_ || page_ < 0) return;
    linkId_ = 0;
    selecting_ = true;
    selDragging_ = selReleased_ = false;
    selAutoKind_.clear();  // a side-button stroke sets it again after this
    selAnchor_ = selLast_ = at;
    requestSelection(at);
    selShown_ = selPending_ - 1;  // answers to an earlier selection's requests are older still
}

void ReaderScreen::requestSelection(Point to) {
    selLast_ = to;
    if (worker_ && selecting_) selPending_ = worker_->select(page_, selAnchor_, to);
}

void ReaderScreen::onSelection(const RenderEvent& e, Nav& nav) {
    // Any answer newer than the one shown is drawn: while the finger keeps moving, each answer is
    // overtaken by the next request before it arrives, and waiting for the latest would freeze
    // the selection until the finger stops. The bar waits for the answer to the last request.
    if (!selecting_ || e.requestId <= selShown_ || e.page != page_) return;
    selShown_ = e.requestId;
    const bool latest = e.requestId == selPending_;
    // A PDF long press where there's no text (or on a scan) draws an area instead, from where it
    // was pressed to where the finger is now.
    if (type_ == DocType::Pdf && !selection_ && (!e.selection || e.selection->text.empty())) {
        selecting_ = false;
        if (refuseReadOnly(nav, false)) return;  // no area in a read-only group
        const bool lifted = selReleased_;
        beginArea(selAnchor_, selLast_, nav);
        if (lifted) endArea(selLast_, nav);
        return;
    }
    if (!e.selection) {
        if (!selection_) selecting_ = false;    // the long-press wasn't on text
        else if (latest && !selDragging_ && selReleased_ && !bar_) selectionDone(nav);  // dragged off the text: keep what was selected
        return;
    }
    if (e.selection->text.empty()) {
        selecting_ = false;
        selection_.reset();
        nav.toast("This page has no selectable text.");
        return;
    }
    // Repaint only the lines that changed: a long selection grows a word at a time.
    const std::vector<Rect> before = selection_ ? selection_->rects : std::vector<Rect>{};
    selection_ = e.selection;
    auto has = [](const std::vector<Rect>& v, const Rect& r) { return std::find(v.begin(), v.end(), r) != v.end(); };
    for (const Rect& r : before)
        if (!has(selection_->rects, r)) nav.damage(r, Waveform::Fast);
    for (const Rect& r : selection_->rects) {
        selTouched_ = selTouched_.united(r);
        if (!has(before, r)) nav.damage(r, Waveform::Fast);
    }
    if (latest && !selDragging_ && selReleased_ && !bar_) selectionDone(nav);
}

void ReaderScreen::selectionDone(Nav& nav) {
    if (selAutoKind_.empty()) return showBar(nav);
    const std::string kind = std::move(selAutoKind_);
    selAutoKind_.clear();
    saveSelection(kind, "", nav);
}

void ReaderScreen::showBar(Nav& nav) {
    if (!selection_) return;
    PluginEntries* e = nav.pluginEntries();
    const bool more = e && !e->actions("selectionAction").empty();
    // A web snapshot or a read-only group: nothing is highlighted, so no colours and no tag row
    // (Search and More… only); in a group, the first time, a toast says why.
    if (!web_ && !preview_) refuseReadOnly(nav, false);
    const bool canHighlight = previewCanSave() || (!web_ && !readOnly_);
    bar_ = !canHighlight ? std::make_unique<AnnotationBar>(AnnotationBar::Mode::Text, boundsOf(selection_->rects), colour_, more)
                : std::make_unique<AnnotationBar>(AnnotationBar::Mode::Create, boundsOf(selection_->rects), colour_, more,
                                                  TagRow(selectionChips(nav), selTags_));
    bar_->setWorking(result_ && result_->running());
    nav.damage(bar_->rect(), Waveform::Ui);
}

void ReaderScreen::onBarTap(Point p, Nav& nav) {
    const AnnotationBar::Hit hit = bar_->hit(p);
    switch (hit.action) {
        case AnnotationBar::Action::Colour:
            colour_ = zoteroColours()[hit.colour].hex;
            bar_->setColour(colour_);
            nav.damage(bar_->rect(), Waveform::Ui);
            break;
        case AnnotationBar::Action::Tag: {  // marks the tag for the highlight about to be made
            const std::string tag = bar_->tags().chips()[static_cast<size_t>(hit.colour)];
            bar_->toggleTag(tag);
            selTags_ = bar_->tags().on();
            nav.damage(bar_->tags().rect(), Waveform::Ui);
            break;
        }
        case AnnotationBar::Action::AddTag:
            pickAnnotationTags(
                nav, selTags_,
                [this, n = &nav](const std::string& tag, bool on) -> std::optional<std::vector<std::string>> {
                    if (!selection_) return std::nullopt;  // gone meanwhile (the page changed)
                    if (on) {
                        if (std::find(selTags_.begin(), selTags_.end(), tag) == selTags_.end()) selTags_.push_back(tag);
                    } else {
                        selTags_.erase(std::remove(selTags_.begin(), selTags_.end(), tag), selTags_.end());
                    }
                    if (bar_) {
                        bar_->tags().setChips(selectionChips(*n, on ? tag : ""));
                        bar_->tags().setOn(selTags_);
                    }
                    return selTags_;
                });
            break;
        case AnnotationBar::Action::Highlight:
            saveSelection("highlight", "", nav);
            break;
        case AnnotationBar::Action::Underline:
            saveSelection("underline", "", nav);
            break;
        case AnnotationBar::Action::Search: {
            const std::string query = selection_ ? selection_->text : std::string{};
            closeSelection(nav);
            if (!query.empty()) nav.push(std::make_unique<BookSearchScreen>(*this, query));
            break;
        }
        case AnnotationBar::Action::More: {
            PluginEntries* e = nav.pluginEntries();
            if (result_) {  // "Working…" tapped: the run stops
                result_->stop();
                result_.reset();
                bar_->setWorking(false);
                nav.damage(bar_->rect(), Waveform::Ui);
                break;
            }
            if (!e) break;
            const Rect before = bar_->rect();
            bar_->showActions(e->actions("selectionAction"));
            nav.damage(before.united(bar_->rect()), Waveform::Ui);
            break;
        }
        case AnnotationBar::Action::Plugin: {
            // The row the user tapped, as the list showed it (plugins may have loaded or restarted
            // since: never send the passage to another plugin than the one picked).
            const auto& listed = bar_->listed();
            if (hit.colour < 0 || hit.colour >= static_cast<int>(listed.size())) break;
            const PluginAction chosen = listed[static_cast<size_t>(hit.colour)];
            PluginEntries* e = nav.pluginEntries();
            bool still = false;
            for (const auto& a : e ? e->actions("selectionAction") : std::vector<PluginAction>{})
                still = still || (a.pluginId == chosen.pluginId && a.id == chosen.id);
            const Rect before = bar_->rect();
            bar_->showActions({});
            nav.damage(before.united(bar_->rect()), before.h > bar_->rect().h ? Waveform::Quality : Waveform::Ui);
            auto item = nav.library().item(row_.key);
            auto att = nav.library().attachment(row_.attachmentKey);
            if (!still) {
                nav.toast(chosen.pluginName + " isn't available right now.");
                break;
            }
            if (!e || !selection_ || (!preview_ && (!item || !att))) break;
            const auto pageLabel = selection_->pageLabel.empty() ? nlohmann::ordered_json(nullptr) : nlohmann::ordered_json(selection_->pageLabel);
            nlohmann::ordered_json target;
            if (preview_) {  // not in the library: no item, no attachment; what it is instead (0.9)
                target = {{"text", selection_->text}, {"item", nullptr}, {"attachment", nullptr}, {"pageLabel", pageLabel},
                          {"preview", {{"title", row_.title}, {"url", preview_->url.empty() ? nlohmann::ordered_json(nullptr)
                                                                                           : nlohmann::ordered_json(preview_->url)}}}};
            } else {
                target = {{"text", selection_->text},
                          {"item", plugins::itemJson(*item, nav.library().isRead(row_.key), nav.library().libraryName(item->lib), nav.library().readingInfo(row_.key))},
                          {"attachment", plugins::attachmentJson(*att)},
                          {"pageLabel", pageLabel}};
            }
            result_ = std::make_unique<PluginResult>(*e, chosen, "selectionAction", std::move(target),
                                                     activePageArea());
            bar_->setWorking(true);
            break;
        }
        case AnnotationBar::Action::Note:  // the tags marked stay for the note's highlight (selTags_)
            nav.damage(bar_->rect(), Waveform::Ui);
            bar_.reset();
            note_.emplace();
            nav.keyboard().show(KeyboardMode::Handwriting);
            noteBox_ = AnnotationEditor::commentRectAbove(nav.keyboard().bounds());
            nav.damage(noteRect(), Waveform::Ui);
            break;
        default:
            break;
    }
}

void ReaderScreen::saveSelection(const std::string& type, const std::string& comment, Nav& nav) {
    if (!selection_) return closeSelection(nav);
    AnnotationRecord a;
    a.parentKey = row_.attachmentKey;
    a.type = type;
    a.text = selection_->text;
    a.comment = comment;
    a.color = colour_;
    a.sortIndex = selection_->sortIndex;
    a.position = selection_->position;
    a.pageLabel = selection_->pageLabel;
    a.localOnly = !selection_->roundTrips;  // §7.5: never upload a place that doesn't round-trip
    a.tags = selTags_;  // the chips marked on the bar
    const bool hasComment = comment.find_first_not_of(" \t\r\n") != std::string::npos;
    if (previewCanSave()) {
        a.key = "preview-ann-" + std::to_string(++previewAnnSeq_);
        const std::string key = a.key;
        previewAnnotations_.push_back(a);
        for (const Rect& r : selection_->rects) {
            HighlightBox b{key, r, shadeOf(colour_), type == "underline"};
            b.color = colour_;
            b.hasComment = hasComment;
            highlights_.push_back(std::move(b));
        }
        nav.device().set(kColourKey, colour_);
        refreshHighlights(nav);
        closeSelection(nav);
        return;
    }
    for (auto it = selTags_.rbegin(); it != selTags_.rend(); ++it) nav.library().rememberAnnotationTag(*it);
    const std::string key = nav.library().createAnnotation(a);
    // Drawn now, where the selection was (as the page will draw it: Selection::rects): the page
    // coming back with it changes nothing on the screen.
    for (const Rect& r : selection_->rects) {
        HighlightBox b{key, r, shadeOf(colour_), type == "underline"};
        b.color = colour_;
        b.hasComment = hasComment;
        highlights_.push_back(std::move(b));
    }
    plugins::annotationEvent(nav.plugins(), nav.library(), "highlightCreated", key);
    nav.device().set(kColourKey, colour_);
    if (a.localOnly) nav.toast("Saved on the Kindle only — this place can't be synced exactly.");
    else nav.sync().pushSoon();
    refreshHighlights(nav);
    closeSelection(nav);
}

void ReaderScreen::closeSelection(Nav& nav) {
    if (note_) nav.keyboard().hide();
    // Repainted: every line the selection covered on the way (inverted with the fast waveform, so
    // without ghosts now), the bar and the note box; not the whole page.
    std::vector<Rect> gone{selTouched_};
    if (selection_) gone.insert(gone.end(), selection_->rects.begin(), selection_->rects.end());
    if (bar_) gone.push_back(bar_->rect());
    if (note_) gone.push_back(noteRect());
    dropSelection();
    for (const Rect& r : gone)
        if (!r.empty()) nav.damage(r, Waveform::Quality);
}

void ReaderScreen::onSyncEvent(const SyncEvent& e, Nav& nav) {
    if (e.kind == SyncEvent::Kind::AnnotationsReady && e.attachmentKey == row_.attachmentKey) sendAnnotations(nav, false);
    // A sync also brings what changed elsewhere (an annotation deleted in Zotero on the computer).
    if (e.kind == SyncEvent::Kind::SyncFinished || e.kind == SyncEvent::Kind::DownloadFinished) {
        const bool isScribbleEvent = e.kind == SyncEvent::Kind::DownloadFinished && e.itemKey == row_.key &&
                                     !e.attachmentKey.empty() && e.attachmentKey != row_.attachmentKey &&
                                     (e.attachmentKey == scribbleAttKey_ ||
                                      (nav.library().scribbleAttachmentFor(row_.key) &&
                                       nav.library().scribbleAttachmentFor(row_.key)->key == e.attachmentKey));
        if (isScribbleEvent && e.error) {
            if (e.error->kind == ErrorKind::NotOnServer) {
                if (auto att = nav.library().scribbleAttachmentFor(row_.key); att && att->md5.empty()) {
                    scribbleServerEmptyKey_ = att->key;
                    if (scribblePendingOpen_ && !scribble_ && !menus_) {
                        const int targetPage = scribblePendingPage_;
                        scribblePendingOpen_ = false;
                        scribblePendingPage_ = 0;
                        openScribble(nav, targetPage);
                    }
                    return;
                }
            }
            if (scribblePendingOpen_) {
                scribblePendingOpen_ = false;
                scribblePendingPage_ = 0;
                nav.toast(e.error->message.empty() ? "Couldn't download Scribbles.pdf." : e.error->message);
            }
            return;
        }
        const int beforeCount = scribblePageCount_;
        refreshScribbleMeta(nav);
        if (scribblePageCount_ != beforeCount && !menus_ && !scribble_ && !trimEditing_ && footerVisible())
            nav.damage(footerArea(), Waveform::Ui);
        if (isScribbleEvent && scribblePendingOpen_ && !scribble_ && !menus_) {
            const int targetPage = scribblePendingPage_;
            scribblePendingOpen_ = false;
            scribblePendingPage_ = 0;
            openScribble(nav, targetPage);
        }
        if (e.kind == SyncEvent::Kind::SyncFinished) sendAnnotations(nav, true);
    }
    if (menus_) menus_->onSyncEvent(e, nav);
}

std::string ReaderScreen::footerLeft() const {
    if (chapter_.empty() && wordsLeft_ <= 0) return {};
    const int64_t minutes = static_cast<int64_t>(std::lround(static_cast<double>(wordsLeft_) / kWordsPerMinute));
    const std::string left = minutes >= 1 ? std::to_string(minutes) + " min left in chapter" : "Less than a minute left";
    return chapter_.empty() ? left : chapter_ + " · " + left;
}

std::string ReaderScreen::footerRight() const {
    if (type_ == DocType::Pdf) return "p. " + std::to_string(shownPage(page_)) + " of " + std::to_string(shownPageCount());
    return std::to_string(static_cast<int>(progress_ * 100)) + "%";
}

void ReaderScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    // Fast path: when a partial damage lies strictly inside the opaque Scratchpad drawer (e.g.,
    // post-stroke settle, erase, undo, tool toggle, page turn), skip blitting the PDF underneath.
    if (scribble_ && !menus_ && !previewClosePrompt_ && !result_ && !scribble_->deleteModalOpen()) {
        double cx0 = 0, cy0 = 0, cx1 = W(), cy1 = H();
        cairo_clip_extents(cr, &cx0, &cy0, &cx1, &cy1);
        if (cy0 >= scribble_->rect().y) {
            const int cur = scribble_->currentPage1Based();
            const bool pinned = scribblePinsByPage_.count(cur) && !scribblePinsByPage_.at(cur).empty();
            scribble_->draw(cr, pinned, scribblePinSummary(cur));
            return;
        }
    }
    const int panY = scribblePanY();
    if (image_ && !error_) {  // white only beside and below the page: the page covers the rest
        const int imgBottom = std::max(0, image_->height - panY);
        fillRect(cr, {image_->width, 0, std::max(0, W() - image_->width), H()}, 255);
        fillRect(cr, {0, imgBottom, W(), std::max(0, H() - imgBottom)}, 255);
    } else {
        fillRect(cr, {0, 0, W(), H()}, 255);
    }
    if (error_) {
        drawBanner(cr, {0, 500, W(), 150}, *error_);
        drawButton(cr, {kMargin, 700, 340, 90}, "Back", true);
        return;
    }
    if (!image_) {
        drawText(cr, "Opening…", {kSerif, 11, 400, false, kSecondary}, {kMargin, 650, W() - 2 * kMargin, 80}, 1, Align::Center);
        return;
    }
    const Rect pdfClip = trimEditing_ ? trimPreviewArea() : scribble_ ? Rect{0, 0, W(), scribble_->rect().y} : activePageArea();
    blit(canvas, *image_, -panY, pdfClip);
    drawHighlights(canvas, highlights_, colorOn_, scribblePinPages_, scribble_ ? scribble_->currentPage1Based() : 0, panY,
                   pdfClip);
    {
        cairo_save(cr);
        cairo_rectangle(cr, pdfClip.x, pdfClip.y, pdfClip.w, pdfClip.h);
        cairo_clip(cr);
        if (panY != 0) cairo_translate(cr, 0, -panY);
        for (const auto& s : inkSaved_)
            if (s.page == page_) strokePaths(cr, s.paths, s.widthPx, inkRgb(s.colour));
        for (const auto& [id, s] : inkSent_)
            if (s.page == page_) strokePaths(cr, s.paths, s.widthPx, inkRgb(s.colour));
        if (inkPage_ == page_) strokePaths(cr, inkPending_, inkWidthPx(), inkRgb(inkColour_));
        if (inkDown_) strokePaths(cr, {inkStroke_}, inkWidthPx(), inkRgb(inkColour_));
        cairo_restore(cr);
    }
    if (selection_) drawSelection(canvas, selection_->rects, pdfClip);
    {  // areas: being drawn (ink), being saved, saved but not yet back with the page
        cairo_save(cr);
        cairo_rectangle(cr, pdfClip.x, pdfClip.y, pdfClip.w, pdfClip.h);
        cairo_clip(cr);
        if (panY != 0) cairo_translate(cr, 0, -panY);
        auto frame = [&](Rect r, const std::string& colour) {
            strokeFrame(cr, r, areaFrameShade(shadeOf(colour)), 3, colorOn_ ? std::optional(zoteroRgb(colour)) : std::nullopt);
        };
        for (const auto& [id, s] : areaSent_)
            if (s.page == page_) frame(s.rect, s.colour);
        for (const auto& s : areaSaved_)
            if (s.page == page_) frame(s.rect, s.colour);
        if (auto r = drawnArea()) strokeFrame(cr, *r, kInk, 3);
        if (editor_)  // the area its bar is for: framed in ink while selected
            for (const auto& b : highlights_)
                if (b.kind == HighlightBox::Kind::Image && b.annotationKey == editor_->key()) strokeFrame(cr, b.rect, kInk, 3);
        cairo_restore(cr);
    }
    // Subtle slice indicator along the right edge when the PDF has multiple slices above the Scratchpad.
    if (scribble_ && maxScribblePanY() > 0 && pdfClip.h > 80) {
        const int maxPan = maxScribblePanY();
        const int contentH = pdfClip.h + maxPan;
        const int trackY = 24;
        const int trackH = pdfClip.h - 48;
        const int thumbH = std::max(44, trackH * pdfClip.h / std::max(1, contentH));
        const int thumbY = trackY + (trackH - thumbH) * panY / std::max(1, maxPan);
        roundedRect(cr, W() - 14, trackY, 6, trackH, 3);
        gray(cr, 232);
        cairo_fill(cr);
        roundedRect(cr, W() - 14, thumbY, 6, thumbH, 3);
        gray(cr, 110);
        cairo_fill(cr);
    }
    if (!scribble_ && !trimEditing_ && footerVisible()) {
        const Rect f = footerArea();
        const bool hasTools = penControls() || scribbleControls();
        const Rect pcr = pageCounterRect();
        const int leftW = std::max(0, pcr.x - 20 - kMargin);
        if (auto b = backLabel())  // after a jump: the way back, where the chapter line was
            drawText(cr, *b, {kSans, 7, 700}, {kMargin, f.y + 10, leftW, 44}, 1);
        else
            drawText(cr, footerLeft(), {kSans, 6.5, 400, false, kTertiary}, {kMargin, f.y + 12, leftW, 40}, 1);
        if (scribbleControls()) {
            const Rect sr = scratchRect();
            // Quiet borderless footer entry: hairline divider + muted pencil glyph + label + faint count.
            cairo_save(cr);
            gray(cr, kRule);
            cairo_set_line_width(cr, 2);
            cairo_move_to(cr, sr.x + 1, sr.y + 18);
            cairo_line_to(cr, sr.x + 1, sr.y + sr.h - 18);
            cairo_stroke(cr);

            const double ix = sr.x + 18;
            const double iy = sr.y + (sr.h - 22) / 2.0;
            const double s = 22.0 / 24.0;
            gray(cr, 100);
            cairo_set_line_width(cr, 2.2);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
            cairo_move_to(cr, ix + 16.5 * s, iy + 3.5 * s);
            cairo_line_to(cr, ix + 20.0 * s, iy + 7.0 * s);
            cairo_line_to(cr, ix + 7.5 * s, iy + 19.5 * s);
            cairo_line_to(cr, ix + 3.0 * s, iy + 20.5 * s);
            cairo_line_to(cr, ix + 4.0 * s, iy + 16.0 * s);
            cairo_close_path(cr);
            cairo_stroke(cr);
            cairo_move_to(cr, ix + 13.5 * s, iy + 20.5 * s);
            cairo_line_to(cr, ix + 20.5 * s, iy + 20.5 * s);
            cairo_stroke(cr);
            cairo_restore(cr);

            const TextStyle lblStyle{kSans, 6.5, 500, false, kSecondary};
            const int textX = sr.x + 48;
            const TextResult res = drawText(cr, "Scratch", lblStyle, {textX, f.y + 12, sr.x + sr.w - textX, 40}, 1);
            if (scribblePageCount_ > 0) {
                const int cntX = textX + res.width + 8;
                drawText(cr, std::to_string(scribblePageCount_), {kSans, 6.5, 400, false, kTertiary},
                         {cntX, f.y + 12, std::max(0, sr.x + sr.w - cntX), 40}, 1);
            }
        }
        if (penControls()) {
            auto dot = [&](double cx, double cy, double r, const std::string& colour) {
                const uint32_t v = zoteroRgb(colour);
                if (colorOn_) rgb(cr, v);
                else gray(cr, colour == "#000000" ? kInk : shadeOf(colour));
                cairo_arc(cr, cx, cy, r, 0, 2 * 3.14159265);
                cairo_fill_preserve(cr);
                gray(cr, 120);
                cairo_set_line_width(cr, 2);
                cairo_stroke(cr);
            };
            const Rect c = colourChipRect();
            if (type_ == DocType::Pdf) {  // the highlight colour, then the ink's
                dot(c.x + 24, c.y + c.h / 2.0, 17, colour_);
                dot(c.x + 64, c.y + c.h / 2.0, 17, inkColour_);
                if (undoShown_) centredText(cr, "Undo", {kSans, 7, 700}, undoRect());
            } else {
                dot(c.x + c.w / 2.0, c.y + c.h / 2.0, 17, colour_);
            }
        }
        drawText(cr, footerRight(), {kSans, 6.5, 400, false, kTertiary}, {pcr.x, f.y + 12, pcr.w, 40}, 1,
                 hasTools ? Align::Center : Align::Right);
    }
    if (bookmarked() && !trimEditing_) {  // a ribbon hanging from the top-right corner
        const double x = W() - 110, w = 54, h = 110;
        cairo_move_to(cr, x, 0);
        cairo_line_to(cr, x + w, 0);
        cairo_line_to(cr, x + w, h);
        cairo_line_to(cr, x + w / 2, h - 22);
        cairo_line_to(cr, x, h);
        cairo_close_path(cr);
        gray(cr, kInk);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 3);  // a white edge: it shows on dark scans too
        gray(cr, 255);
        cairo_stroke(cr);
    }
    if (trimEditing_) drawTrimOverlay(cr);
    if (bar_) bar_->draw(cr, colorOn_);
    if (paletteOpen_ && !menus_) {
        const bool isPdf = type_ == DocType::Pdf;
        const FooterPenLayout pl = footerPenLayout(isPdf);
        const Rect p = pl.bounds;
        roundedRect(cr, p.x + 1.5, p.y + 1.5, p.w - 3, p.h - 3, 18);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);

        const TextStyle kicker{kSans, 6, 700, false, kTertiary};
        const TextStyle label{kSans, 7.5, 500};
        auto drawDot = [&](const Rect& d, const std::string& hex, const char* name, bool chosen) {
            const double cx = d.x + d.w / 2.0;
            const double cy = d.y + pl.dotR + 12;
            if (colorOn_) rgb(cr, hex == "#000000" ? 0x000000u : zoteroRgb(hex));
            else gray(cr, hex == "#000000" ? kInk : shadeOf(hex));
            cairo_arc(cr, cx, cy, pl.dotR, 0, 2 * 3.14159265);
            cairo_fill_preserve(cr);
            gray(cr, 120);
            cairo_set_line_width(cr, 2);
            cairo_stroke(cr);
            if (chosen) {
                gray(cr, kInk);
                cairo_set_line_width(cr, 4.5);
                cairo_arc(cr, cx, cy, pl.dotR + 7, 0, 2 * 3.14159265);
                cairo_stroke(cr);
            }
            const int nameY = static_cast<int>(cy + pl.dotR + 10);
            const double namePt = d.w < 92 ? 4.8 : 5.2;
            centredText(cr, name, {kSans, namePt, chosen ? 700 : 400, false, kSecondary},
                        {d.x - 4, nameY, d.w + 8, std::max(24, d.y + d.h - nameY)});
        };

        // Pen actions (both PDF and EPUB).
        const int nAct = penActionCount(isPdf);
        const PenAction curPen = effectivePenAction(false);
        const PenAction curBtn = effectivePenAction(true);
        drawText(cr, "PEN ACTIONS", kicker, {p.x + pl.padX, pl.actionsKickerY, p.w - 2 * pl.padX, pl.kickerH}, 1);
        centredText(cr, "Pen", label, {p.x + pl.padX, pl.penModeY, pl.labelW, pl.rowH}, Align::Left);
        for (int i = 0; i < nAct; ++i) {
            const PenAction a = penActionAt(isPdf, i);
            drawButton(cr, palettePenModeRect(i), penActionName(a), curPen == a);
        }
        centredText(cr, "Side button", label, {p.x + pl.padX, pl.sideBtnY, pl.labelW, pl.rowH}, Align::Left);
        for (int i = 0; i < nAct; ++i) {
            const PenAction a = penActionAt(isPdf, i);
            drawButton(cr, paletteSideButtonRect(i), penActionName(a), curBtn == a);
        }

        // Colours & Ink.
        hRule(cr, pl.divY, p.x + pl.padX, p.x + p.w - pl.padX, 220);
        drawText(cr, isPdf ? "COLOURS & INK" : "HIGHLIGHT COLOUR", kicker,
                 {p.x + pl.padX, pl.styleKickerY, p.w - 2 * pl.padX, pl.kickerH}, 1);
        centredText(cr, "Highlight", label, {p.x + pl.padX, pl.hlDotsY, pl.labelW, pl.dotRowH - 24}, Align::Left);
        for (int i = 0; i < 8; ++i) {
            const auto& c = zoteroColours()[i];
            drawDot(paletteDotRect(0, i), c.hex, c.name, colour_ == c.hex);
        }

        if (isPdf) {
            static const char* widths[] = {"Thin", "Medium", "Thick"};
            centredText(cr, "Ink width", label, {p.x + pl.padX, pl.penWidthY, pl.labelW, pl.rowH}, Align::Left);
            for (int i = 0; i < 3; ++i) drawButton(cr, palettePenWidthRect(i), widths[i], penWidth_ == i);
            centredText(cr, "Ink colour", label, {p.x + pl.padX, pl.inkDotsY, pl.labelW, pl.dotRowH - 24}, Align::Left);
            for (int i = 0; i < 9; ++i) {
                const std::string hex = i == 0 ? "#000000" : zoteroColours()[i - 1].hex;
                const char* name = i == 0 ? "Black" : zoteroColours()[i - 1].name;
                drawDot(paletteDotRect(1, i), hex, name, inkColour_ == hex);
            }
        }
    }
    if (notePopup_) notePopup_->draw(cr);
    if (editor_) editor_->draw(cr, colorOn_);
    if (note_) {
        const Rect n = noteRect();
        roundedRect(cr, n.x + 1.5, n.y + 1.5, n.w - 3, n.h - 3, 18);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        drawText(cr, "Note", {kSans, 8, 500}, {n.x + 30, n.y + 24, n.w - 390, 50}, 1);
        drawButton(cr, noteCancelRect(n), "Cancel", false);
        drawButton(cr, noteSaveRect(n), "Save", true);
        const bool empty = note_->text().empty();
        const TextStyle style{kSerif, 9, 400, false, empty ? kTertiary : kInk};
        const Rect text{n.x + 30, n.y + 84, n.w - 60, 110};
        if (empty) drawText(cr, "Type a note…", style, text, 2);
        else drawEditableMultiLine(cr, *note_, style, text, 2, true);
        drawText(cr, "Return saves", {kSans, 6, 400, false, kTertiary}, {n.x + 30, n.y + n.h - 56, n.w - 60, 40}, 1,
                 Align::Right);
    }
    if ((((areaArmed_ || zoomArmed_) && !areaDrawing_) || noteArmed_ || scribblePinArmed_) && !menus_) {
        const Rect b = areaBannerRect();
        roundedRect(cr, b.x + 1.5, b.y + 1.5, b.w - 3, b.h - 3, 14);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 3);
        gray(cr, kInk);
        cairo_stroke(cr);
        const Rect cancel = areaCancelRect();
        const std::string prompt = scribblePinArmed_
                                       ? "Tap the paper to pin Scribbles p. " +
                                             std::to_string(scribble_ ? scribble_->currentPage1Based() : 1) + "."
                                   : noteArmed_ ? "Tap where the note goes."
                                   : zoomArmed_ ? "Drag across the area to zoom."
                                                : "Drag across the area to mark.";
        centredText(cr, prompt, {kSans, 8, 500}, {b.x + 36, b.y, cancel.x - b.x - 60, b.h}, Align::Left);
        drawButton(cr, cancel, "Cancel", false);
    }
    if (zoomResetShown()) {
        const Rect zr = zoomResetRect();
        roundedRect(cr, zr.x + 1.5, zr.y + 1.5, zr.w - 3, zr.h - 3, 16);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        centredText(cr, "‹ Back to full page", {kSans, 8, 700, false, kInk}, zr);
    }
    if (backPillShown()) {
        const Rect br = backPillRect();
        roundedRect(cr, br.x + 1.5, br.y + 1.5, br.w - 3, br.h - 3, 16);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        const std::string shortBack =
            back_.back().page >= 0 ? "‹ Back to page " + std::to_string(shownPage(back_.back().page)) : "‹ Back";
        centredText(cr, shortBack, {kSans, 7.5, 700, false, kInk}, {br.x + 16, br.y, br.w - 32, br.h});
    }
    if (undoPillShown()) {
        const Rect ur = undoPillRect();
        roundedRect(cr, ur.x + 1.5, ur.y + 1.5, ur.w - 3, ur.h - 3, 16);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3);
        cairo_stroke(cr);
        centredText(cr, "Undo", {kSans, 7.5, 700, false, kInk}, ur);
    }
    if (question_ && !menus_) {
        const Rect b = positionBannerRect();
        roundedRect(cr, b.x + 1.5, b.y + 1.5, b.w - 3, b.h - 3, 14);
        gray(cr, 255);
        cairo_fill_preserve(cr);
        cairo_set_line_width(cr, 3);
        gray(cr, kInk);
        cairo_stroke(cr);
        const Rect go = positionGoRect();
        drawText(cr, question_->text, {kSans, 8, 500}, {b.x + 36, b.y + 30, go.x - b.x - 60, b.h - 50}, 2);
        drawButton(cr, go, "Go", true);
        drawButton(cr, positionStayRect(), "Stay", false);
    }
    if (endPrompt_ && !menus_) {
        const Rect p = endPromptRect();
        fillRect(cr, p, 255);
        fillRect(cr, {p.x, p.y, p.w, 3}, kInk);
        drawText(cr, "The end", {kSans, 7, 500, false, kSecondary}, {kMargin, p.y + 34, p.w - 2 * kMargin, 44}, 1);
        drawText(cr, row_.title.empty() ? "Untitled" : row_.title, {kSerif, 9, 700},
                 {kMargin, p.y + 88, p.w - 2 * kMargin, 60}, 1);
        drawButton(cr, endPromptButtonRect(), "Mark as read", true);
    }
    if (linkPopup_ && !menus_) {
        const Rect p = linkPopupRect();
        fillRect(cr, p, 255);
        fillRect(cr, {p.x, p.y, p.w, 3}, kInk);
        const int w = p.w - 2 * kMargin;
        const LinkInfo& l = *linkPopup_;
        drawText(cr, l.label, {kSans, 7, 500, false, kSecondary}, {kMargin, p.y + 34, w, 44}, 1);
        const Rect button = linkButtonRect();
        const int textBottom = (button.empty() ? p.y + p.h - 30 : button.y - 30);
        if (l.kind == LinkInfo::Kind::Web)
            drawText(cr, l.url, {kSans, 8.5, 500}, {kMargin, p.y + 88, w, textBottom - p.y - 88}, 4);
        else
            drawText(cr, l.text, {kSerif, 8.5, 400}, {kMargin, p.y + 88, w, textBottom - p.y - 88}, 12);
        if (!button.empty())
            drawButton(cr, button, linkButtonLabel(), false);
    }
    if (result_ && !menus_) result_->draw(cr);
    if (scribble_ && !menus_) {
        const int cur = scribble_->currentPage1Based();
        const bool pinned = scribblePinsByPage_.count(cur) && !scribblePinsByPage_.at(cur).empty();
        scribble_->draw(cr, pinned, scribblePinSummary(cur));
    }
    if (previewClosePrompt_) previewClosePrompt_->draw(cr);
    if (menus_) menus_->draw(canvas);
}

// --- Getting around: Back, bookmarks, Go to ---------------------------------------------------

void ReaderScreen::markJumpOrigin() {
    pendingGo_.reset();  // this jump instead
    bookmarkArriving_ = false;  // a corner tap was for the page a turn brought, not where this jump goes
    turnTarget_ = -1;  // a jump: where it lands is the worker's to say
    turnsSinceJump_ = 0;
    if (page_ < 0 || position_.value.empty() || layoutPending_) return;
    arriving_ = true;
    if (!back_.empty() && back_.back().page == page_ && page_ >= 0) return;
    back_.push_back({position_, page_});
}

std::optional<std::string> ReaderScreen::backLabel() const {
    if (back_.empty()) return std::nullopt;
    // The page number only while the layout it was counted in lasts.
    std::string label = back_.back().page >= 0 ? "‹ Back to page " + std::to_string(shownPage(back_.back().page)) : "‹ Back";
    if (!chapter_.empty()) label += " · " + chapter_;  // where you are now, as the footer said
    return label;
}

Rect ReaderScreen::backRect() { return {0, H() - kFooterH, W() * 3 / 5, kFooterH}; }

void ReaderScreen::back(Nav& nav) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    if (turning_ || back_.empty()) return;
    const BackEntry to = back_.back();
    back_.pop_back();
    turnsSinceJump_ = 0;
    pendingGo_.reset();  // Back instead
    bookmarkArriving_ = false;
    commitInk();
    clearZoomForNavigation();
    turning_ = true;
    turnTarget_ = -1;
    // The page (the view, in PDF column view) while its layout lasts; else the position.
    if (to.page >= 0) worker_->show(to.page);
    else worker_->showPosition(to.pos);
    if (footerVisible()) nav.damage(footerArea(), Waveform::Ui);
    else nav.damage(backPillRect(), Waveform::Quality);
}

Rect ReaderScreen::bookmarkRect() { return {W() - 150, 0, 150, 160}; }

int ReaderScreen::markPage(const std::string& position) const {
    for (const auto& [pos, page] : markPlaces_)
        if (pos == position) return page;
    return -1;
}

bool ReaderScreen::bookmarked() const {
    if (page_ < 0) return false;
    for (const auto& m : marks_)  // a page's mark, on all its views (PDF column view)
        if (const int p = markPage(m.position); p >= 0 && p / views_ == page_ / views_) return true;
    return false;
}

std::vector<TocEntry> ReaderScreen::bookmarks() const {
    std::vector<TocEntry> out;
    for (const auto& m : marks_) {
        const int page = markPage(m.position);
        if (page < 0) continue;
        // The page number shows beside it, as in the chapter list.
        out.push_back({m.chapter.empty() ? "Bookmark" : m.chapter, 0, {m.position}, page});
    }
    std::stable_sort(out.begin(), out.end(), [](const TocEntry& a, const TocEntry& b) { return a.page < b.page; });
    return out;
}

void ReaderScreen::sendBookmarks() {
    if (!worker_) return;
    std::vector<DocPosition> positions;
    for (const auto& m : marks_) positions.push_back({m.position});
    worker_->setBookmarks(std::move(positions));
}

void ReaderScreen::toggleBookmark(Nav& nav) {
    if (bookmarked()) {
        for (const auto& m : marks_)
            if (const int p = markPage(m.position); p >= 0 && p / views_ == page_ / views_)
                nav.library().removeBookmark(row_.attachmentKey, m.position);
    } else {
        nav.library().addBookmark(row_.attachmentKey, {position_.value, chapter_, nav.nowMs()});
    }
    marks_ = nav.library().bookmarks(row_.attachmentKey);
    nav.damage(bookmarkRect(), Waveform::Quality);  // a removed ribbon goes now; an added one with the page
    sendBookmarks();  // the page comes again, with or without its ribbon
}

void ReaderScreen::goToPage(int page) {
    menus_.reset();
    turnTo(page * views_);  // a PDF page: its first view
}

void ReaderScreen::openGoToPage(Nav& nav) {
    if (!ready() || shownPageCount() <= 1) return;
    ReaderScreen* r = this;
    nav.push(std::make_unique<GoToPageScreen>(shownPageCount(), shownPage(page_) - 1,
                                              [r](int page) { r->goToPage(page); }));
}

int ReaderScreen::shownPage(int page) const { return page / views_ + 1; }

void ReaderScreen::jumpToHit(const SearchHit& h) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    // A PDF hit knows its view (column view); its position only the page.
    if (type_ != DocType::Pdf || h.page < 0 || (pageCount_ > 0 && h.page >= pageCount_)) return jumpTo(h.pos);
    menus_.reset();
    if (!worker_) return;
    linkId_ = 0;
    markJumpOrigin();
    commitInk();
    clearZoomForNavigation();
    turning_ = true;
    worker_->show(h.page);
}
int ReaderScreen::shownPageCount() const { return (pageCount_ + views_ - 1) / views_; }

// --- Links ---------------------------------------------------------------------------------

const LinkBox* ReaderScreen::linkNear(Point p) const {
    if (turning_ || layoutPending_ || links_.empty() || !worker_) return nullptr;
    const Rect page = activePageArea();
    const int strip = page.w * 8 / 100;  // the outer strips always turn the page
    if (p.x < page.x + strip || p.x >= page.x + page.w - strip) return nullptr;
    constexpr int kSlack = 14;   // fingers are wider than a note mark
    constexpr int kTarget = 96;  // ~8 mm: a dagger a few pixels wide is still hit by a fingertip
    const LinkBox* best = nullptr;
    int bestDistance = 0;
    for (const LinkBox& b : links_) {
        const int w = std::max(b.rect.w + 2 * kSlack, kTarget), h = std::max(b.rect.h + 2 * kSlack, kTarget);
        const Point c = b.rect.center();
        const Rect r{c.x - w / 2, c.y - h / 2, w, h};
        if (!r.contains(p)) continue;
        const int d = std::abs(c.x - p.x) + std::abs(c.y - p.y);
        if (!best || d < bestDistance) {
            best = &b;
            bestDistance = d;
        }
    }
    return best;
}

bool ReaderScreen::tapLink(Point p, Nav&) {
    const LinkBox* best = linkNear(p);
    if (!best) return false;
    linkId_ = worker_->linkAt(page_, best->index);
    return true;
}

void ReaderScreen::followLink(const LinkInfo& l) {
    dropArea();  // a jump or a turn ends Mark an area and a half-drawn area
    if (!worker_ || (l.target.value.empty() && l.targetPage < 0)) return;
    markJumpOrigin();
    commitInk();
    clearZoomForNavigation();
    turning_ = true;
    if (!l.target.value.empty()) worker_->showPosition(l.target);
    else worker_->show(l.targetPage);
}

Rect ReaderScreen::linkPopupRect() const {
    if (!linkPopup_) return {};
    const Rect page = activePageArea();
    const int w = page.w - 2 * kMargin;
    const std::string& text = linkPopup_->kind == LinkInfo::Kind::Web ? linkPopup_->url : linkPopup_->text;
    const int textH = measureText(text, {kSerif, 8.5, 400}, w, 12).height;
    const bool button = linkPopup_->kind != LinkInfo::Kind::Web && linkPopup_->targetPage >= 0;
    const int h = std::min(page.h * 11 / 20, 40 + 54 + textH + (button ? 40 + 90 : 0) + 40);
    return {0, page.y + page.h - h, page.w, h};
}

std::string ReaderScreen::linkButtonLabel() const {
    if (!linkPopup_) return "";
    return linkPopup_->kind == LinkInfo::Kind::Note ? "Go to note" : "Go to page " + std::to_string(shownPage(linkPopup_->targetPage));
}

Rect ReaderScreen::endPromptRect() const {
    if (!endPrompt_) return {};
    const Rect page = activePageArea();
    const int h = 40 + 54 + 60 + 40 + 90 + 40;
    return {0, page.y + page.h - h, page.w, h};
}

Rect ReaderScreen::endPromptButtonRect() const {
    if (!endPrompt_) return {};
    const Rect p = endPromptRect();
    return {kMargin, p.y + p.h - 40 - 90, 420, 90};
}

Rect ReaderScreen::linkButtonRect() const {
    if (!linkPopup_ || linkPopup_->kind == LinkInfo::Kind::Web || linkPopup_->targetPage < 0) return {};
    const Rect p = linkPopupRect();
    return {kMargin, p.y + p.h - 40 - 90, 420, 90};
}

std::optional<std::string> ReaderScreen::positionQuestion() const {
    if (!question_) return std::nullopt;
    return question_->text;
}

Rect ReaderScreen::positionBannerRect() { return {kMargin / 2, 30, W() - kMargin, 190}; }
Rect ReaderScreen::positionStayRect() {
    const Rect b = positionBannerRect();
    return {b.x + b.w - 30 - 180, b.y + (b.h - 96) / 2, 180, 96};
}
Rect ReaderScreen::positionGoRect() {
    const Rect s = positionStayRect();
    return {s.x - 24 - 180, s.y, 180, s.h};
}

void ReaderScreen::answerPosition(bool go, Nav& nav) {
    if (!question_) return;
    nav.library().answerRemotePosition(row_.attachmentKey, go, remoteVersion_);
    if (go && worker_) {
        dropArea();
        markJumpOrigin();
        commitInk();  // its strokes belong to the page it leaves
        clearZoomForNavigation();
        turning_ = true;
        worker_->showZotero(remoteValue_);  // placed in the pages as they are now (a PDF page: its first view)
    }
    question_.reset();
    nav.damage(positionBannerRect(), Waveform::Quality);  // the page under it, without ghosts
}

// --- Areas ---------------------------------------------------------------------------------

Rect ReaderScreen::areaRectFor(Point to) const {
    const Rect r{std::min(areaFrom_.x, to.x), std::min(areaFrom_.y, to.y), std::abs(to.x - areaFrom_.x),
                 std::abs(to.y - areaFrom_.y)};
    const Rect pa = activePageArea();
    return r.intersected(pageBox_.empty() ? pa : pageBox_.intersected(pa));
}

std::optional<Rect> ReaderScreen::drawnArea() const {
    if (!areaDrawing_) return std::nullopt;
    return areaRectFor(areaDrawnTo_);
}

Rect ReaderScreen::areaBannerRect() { return {kMargin / 2, 30, W() - kMargin, 150}; }
Rect ReaderScreen::areaCancelRect() {
    const Rect b = areaBannerRect();
    return {b.x + b.w - 30 - 220, b.y + (b.h - 96) / 2, 220, 96};
}

Rect ReaderScreen::zoomResetRect() { return {kMargin / 2, 42, 420, 96}; }

Rect ReaderScreen::zoomResetHitRect() {
    const Rect r = zoomResetRect();
    const int pad = 28;
    return Rect{r.x - pad, r.y - pad, r.w + 2 * pad, r.h + 2 * pad}.intersected(pageArea());
}

bool ReaderScreen::zoomResetShown() const {
    return isZoomed() && !fullscreenSetting_ && image_ && !error_ && !menus_ && !trimEditing_ && !areaArmed_ && !zoomArmed_ &&
           !noteArmed_ && !scribblePinArmed_ && !question_ && !areaDrawing_ && !scribble_ && !editor_ && !note_ && !selecting_ &&
           !selection_ && !bar_ && !notePopup_ && !paletteOpen_ && !linkPopup_ && !endPrompt_ &&
           !(result_ && result_->shown());
}

void ReaderScreen::applyZoom(float x0, float y0, float x1, float y1, Nav& nav) {
    if (std::abs(layout_.zoomX0 - x0) < 1e-5f && std::abs(layout_.zoomY0 - y0) < 1e-5f &&
        std::abs(layout_.zoomX1 - x1) < 1e-5f && std::abs(layout_.zoomY1 - y1) < 1e-5f)
        return;
    commitInk();
    if (linkPopup_) {
        nav.damage(linkPopupRect(), Waveform::Quality);
        linkPopup_.reset();
    }
    if (editor_) closeEditor(nav);
    if (selection_ || selecting_ || note_) closeSelection(nav);
    linkId_ = 0;
    layout_.zoomX0 = x0;
    layout_.zoomY0 = y0;
    layout_.zoomX1 = x1;
    layout_.zoomY1 = y1;
    if (!worker_ || !ready()) return;
    layoutPending_ = true;
    layoutId_ = worker_->setLayout(layout_, position_);
}

void ReaderScreen::resetZoom(Nav& nav) {
    if (!isZoomed()) return;
    zoomResetPending_ = true;
    applyZoom(0, 0, 0, 0, nav);
}

void ReaderScreen::zoomToScreenRect(Rect r, Nav& nav) {
    float nx0 = 0, ny0 = 0, nx1 = 1, ny1 = 1;
    if (pageView_.valid()) {
        auto toNormX = [&](int sx) {
            return std::clamp(static_cast<float>(((sx - pageView_.dx) / pageView_.scale - pageView_.x0) / pageView_.w),
                              0.0f, 1.0f);
        };
        auto toNormY = [&](int sy) {
            return std::clamp(static_cast<float>(((sy - pageView_.dy) / pageView_.scale - pageView_.y0) / pageView_.h),
                              0.0f, 1.0f);
        };
        nx0 = toNormX(r.x);
        ny0 = toNormY(r.y);
        nx1 = toNormX(r.x + r.w);
        ny1 = toNormY(r.y + r.h);
    } else {
        const Rect base = pageBox_.empty() ? activePageArea() : pageBox_;
        const float curX0 = layout_.hasZoom() ? layout_.zoomX0 : 0.0f;
        const float curY0 = layout_.hasZoom() ? layout_.zoomY0 : 0.0f;
        const float curW = layout_.hasZoom() ? (layout_.zoomX1 - layout_.zoomX0) : 1.0f;
        const float curH = layout_.hasZoom() ? (layout_.zoomY1 - layout_.zoomY0) : 1.0f;
        nx0 = curX0 + std::clamp(static_cast<float>(r.x - base.x) / std::max(1, base.w), 0.0f, 1.0f) * curW;
        ny0 = curY0 + std::clamp(static_cast<float>(r.y - base.y) / std::max(1, base.h), 0.0f, 1.0f) * curH;
        nx1 = curX0 + std::clamp(static_cast<float>(r.x + r.w - base.x) / std::max(1, base.w), 0.0f, 1.0f) * curW;
        ny1 = curY0 + std::clamp(static_cast<float>(r.y + r.h - base.y) / std::max(1, base.h), 0.0f, 1.0f) * curH;
    }
    if (nx1 < nx0) std::swap(nx0, nx1);
    if (ny1 < ny0) std::swap(ny0, ny1);
    constexpr float kMinNorm = 0.08f;
    float nw = std::max(kMinNorm, nx1 - nx0);
    float nh = std::max(kMinNorm, ny1 - ny0);
    const float cx = (nx0 + nx1) * 0.5f, cy = (ny0 + ny1) * 0.5f;
    // Expand the tighter side to match activePageArea()'s aspect ratio so the zoomed viewport fills the screen.
    const Rect pa = activePageArea();
    const double scrAspect = static_cast<double>(pa.w) / std::max(1, pa.h);
    const double pageAspect = pageView_.valid() ? static_cast<double>(pageView_.w) / pageView_.h : scrAspect;
    const float targetRatio = static_cast<float>(scrAspect / std::max(0.1, pageAspect));
    if (nw / nh < targetRatio) nw = std::min(1.0f, nh * targetRatio);
    else nh = std::min(1.0f, nw / targetRatio);
    nw = std::min(nw, 1.0f);
    nh = std::min(nh, 1.0f);
    if (nw >= 0.98f && nh >= 0.98f) {
        if (isZoomed()) resetZoom(nav);
        return;
    }
    nx0 = std::clamp(cx - nw * 0.5f, 0.0f, 1.0f - nw);
    ny0 = std::clamp(cy - nh * 0.5f, 0.0f, 1.0f - nh);
    applyZoom(nx0, ny0, nx0 + nw, ny0 + nh, nav);
}

void ReaderScreen::panZoom(Direction dir, Nav& nav) {
    if (!isZoomed()) return;
    const float zw = layout_.zoomX1 - layout_.zoomX0;
    const float zh = layout_.zoomY1 - layout_.zoomY0;
    float x0 = layout_.zoomX0, y0 = layout_.zoomY0;
    const float stepX = zw * 0.70f, stepY = zh * 0.70f;
    switch (dir) {
        case Direction::Left: x0 = std::clamp(x0 + stepX, 0.0f, 1.0f - zw); break;
        case Direction::Right: x0 = std::clamp(x0 - stepX, 0.0f, 1.0f - zw); break;
        case Direction::Up: y0 = std::clamp(y0 + stepY, 0.0f, 1.0f - zh); break;
        case Direction::Down: y0 = std::clamp(y0 - stepY, 0.0f, 1.0f - zh); break;
        case Direction::None: return;
    }
    if (std::abs(x0 - layout_.zoomX0) > 1e-4f || std::abs(y0 - layout_.zoomY0) > 1e-4f) {
        applyZoom(x0, y0, x0 + zw, y0 + zh, nav);
        return;
    }
    // Already at the edge in this direction: turn to the next (Left/Up) or previous (Right/Down)
    // page, preserving the zoom size at the natural entry edge of the destination page.
    const int delta = (dir == Direction::Left || dir == Direction::Up) ? +1 : -1;
    float nx0 = layout_.zoomX0;
    float ny0 = layout_.zoomY0;
    if (dir == Direction::Left) {
        nx0 = 0.0f;
        ny0 = 0.0f;
    } else if (dir == Direction::Right) {
        nx0 = 1.0f - zw;
        ny0 = 1.0f - zh;
    } else if (dir == Direction::Up) {
        ny0 = 0.0f;
    } else if (dir == Direction::Down) {
        ny0 = 1.0f - zh;
    }
    turnWithZoom(delta, nav, nx0, ny0, nx0 + zw, ny0 + zh);
}

// --- Manual PDF margin trim editor -----------------------------------------------------------

namespace {

Rect trimButtonRect(int index) {
    const Rect bar = ReaderScreen::trimBarRect();
    constexpr int kGap = 18;
    const int avail = W() - 2 * kMargin - 3 * kGap;
    const int bw = avail / 4;
    const int x = kMargin + index * (bw + kGap);
    return {x, bar.y + 58, index == 3 ? (W() - kMargin - x) : bw, 86};
}

}  // namespace

Rect ReaderScreen::trimPreviewArea() { return {0, 0, W(), std::max(1, H() - kTrimBarH)}; }
Rect ReaderScreen::trimBarRect() { return {0, H() - kTrimBarH, W(), kTrimBarH}; }
Rect ReaderScreen::trimCancelRect() { return trimButtonRect(0); }
Rect ReaderScreen::trimAutoRect() { return trimButtonRect(1); }
Rect ReaderScreen::trimFullRect() { return trimButtonRect(2); }
Rect ReaderScreen::trimApplyRect() { return trimButtonRect(3); }

Rect ReaderScreen::trimPageRect() const {
    const Rect area = trimPreviewArea();
    if (pageBox_.empty()) return area;
    const Rect p = pageBox_.intersected(area);
    return p.empty() ? area : p;
}

Rect ReaderScreen::trimBoxScreenRectFor(float x0, float y0, float x1, float y1) const {
    const Rect pb = trimPageRect();
    const int sx0 = pb.x + static_cast<int>(std::lround(std::clamp(x0, 0.0f, 1.0f) * pb.w));
    const int sy0 = pb.y + static_cast<int>(std::lround(std::clamp(y0, 0.0f, 1.0f) * pb.h));
    const int sx1 = pb.x + static_cast<int>(std::lround(std::clamp(x1, 0.0f, 1.0f) * pb.w));
    const int sy1 = pb.y + static_cast<int>(std::lround(std::clamp(y1, 0.0f, 1.0f) * pb.h));
    return {sx0, sy0, std::max(2, sx1 - sx0), std::max(2, sy1 - sy0)};
}

Rect ReaderScreen::trimBoxScreenRect() const {
    return trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
}

ReaderScreen::TrimHandle ReaderScreen::hitTestTrimHandle(Point p) const {
    const Rect r = trimBoxScreenRectFor(trimX0_, trimY0_, trimX1_, trimY1_);
    const int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
    const int cornerReach = std::min(68, std::max(24, std::min(r.w, r.h) / 3));

    auto distSqPt = [](Point a, int bx, int by) {
        const int dx = a.x - bx, dy = a.y - by;
        return dx * dx + dy * dy;
    };
    struct Corner {
        TrimHandle h;
        int x, y;
    };
    const Corner corners[4] = {{TrimHandle::TopLeft, x0, y0},
                               {TrimHandle::TopRight, x1, y0},
                               {TrimHandle::BottomLeft, x0, y1},
                               {TrimHandle::BottomRight, x1, y1}};
    int bestCornerDist = cornerReach * cornerReach;
    TrimHandle bestCorner = TrimHandle::None;
    for (const Corner& c : corners) {
        const int d2 = distSqPt(p, c.x, c.y);
        if (d2 <= bestCornerDist) {
            bestCornerDist = d2;
            bestCorner = c.h;
        }
    }
    if (bestCorner != TrimHandle::None) return bestCorner;

    // Outer corner quadrants outside the crop box map to their respective corner.
    if (p.x < x0 && p.y < y0) return TrimHandle::TopLeft;
    if (p.x > x1 && p.y < y0) return TrimHandle::TopRight;
    if (p.x < x0 && p.y > y1) return TrimHandle::BottomLeft;
    if (p.x > x1 && p.y > y1) return TrimHandle::BottomRight;

    // Outer side margins map directly to that edge so grabbing from the margin never misses.
    if (p.x < x0) return TrimHandle::Left;
    if (p.x > x1) return TrimHandle::Right;
    if (p.y < y0) return TrimHandle::Top;
    if (p.y > y1) return TrimHandle::Bottom;

    // Inside the box: grab the nearest edge if close, otherwise pan the entire box.
    const int edgeReach = std::min(60, std::max(20, std::min(r.w, r.h) / 4));
    const int dL = p.x - x0, dR = x1 - p.x, dT = p.y - y0, dB = y1 - p.y;
    const int minD = std::min({dL, dR, dT, dB});
    if (minD <= edgeReach) {
        if (minD == dL) return TrimHandle::Left;
        if (minD == dR) return TrimHandle::Right;
        if (minD == dT) return TrimHandle::Top;
        return TrimHandle::Bottom;
    }
    return TrimHandle::Move;
}

void ReaderScreen::beginTrimEdit(Nav& nav) {
    closeMenus(nav);
    if (type_ != DocType::Pdf || !ready()) return;
    commitInk();
    if (linkPopup_) linkPopup_.reset();
    if (editor_) closeEditor(nav);
    if (selection_ || selecting_ || note_) closeSelection(nav);
    dropArea();
    paletteOpen_ = false;
    linkId_ = 0;

    trimSavedLayout_ = layout_;
    trimEditing_ = true;
    trimDrag_ = TrimHandle::None;
    if (trimSavedLayout_.hasTrimBox()) {
        trimX0_ = trimSavedLayout_.trimX0;
        trimY0_ = trimSavedLayout_.trimY0;
        trimX1_ = trimSavedLayout_.trimX1;
        trimY1_ = trimSavedLayout_.trimY1;
        trimSuggestOnLand_ = false;
    } else {
        trimX0_ = 0.06f;
        trimY0_ = 0.06f;
        trimX1_ = 0.94f;
        trimY1_ = 0.94f;
        trimSuggestOnLand_ = true;
    }
    trimDrawnX0_ = trimX0_;
    trimDrawnY0_ = trimY0_;
    trimDrawnX1_ = trimX1_;
    trimDrawnY1_ = trimY1_;

    Layout preview = layout_;
    preview.trimMargins = false;
    preview.columnView = false;
    preview.clearZoom();
    preview.width = trimPreviewArea().w;
    preview.height = trimPreviewArea().h;
    layout_ = preview;
    layoutPending_ = true;
    trimWaitingPage_ = true;
    turnTarget_ = -1;
    layoutId_ = worker_->setLayout(preview, position_);
    if (nav.systemInk()) nav.setSystemInk(false);
    nav.damage(trimBarRect(), Waveform::Ui);
}

void ReaderScreen::cancelTrimEdit(Nav& nav) {
    if (!trimEditing_) return;
    trimEditing_ = false;
    trimWaitingPage_ = false;
    trimSuggestOnLand_ = false;
    trimDrag_ = TrimHandle::None;
    Layout restored = trimSavedLayout_;
    fitLayout(restored, type_, twoColumnsSetting_, hideFooterSetting_);
    layout_ = restored;
    if (worker_ && ready()) {
        layoutPending_ = true;
        turnTarget_ = -1;
        layoutId_ = worker_->setLayout(restored, position_);
    }
    if (nav.systemInk() != wantsSystemInk()) nav.setSystemInk(wantsSystemInk());
    nav.damage({0, 0, W(), H()}, Waveform::Quality);
}

void ReaderScreen::applyTrimEdit(Nav& nav) {
    if (!trimEditing_) return;
    trimEditing_ = false;
    trimWaitingPage_ = false;
    trimSuggestOnLand_ = false;
    trimDrag_ = TrimHandle::None;
    Layout next = trimSavedLayout_;
    next.trimMargins = true;
    next.columnView = false;
    next.clearZoom();
    next.trimX0 = std::clamp(trimX0_, 0.0f, 1.0f);
    next.trimY0 = std::clamp(trimY0_, 0.0f, 1.0f);
    next.trimX1 = std::clamp(trimX1_, next.trimX0 + 0.10f, 1.0f);
    next.trimY1 = std::clamp(trimY1_, next.trimY0 + 0.10f, 1.0f);
    fitLayout(next, type_, twoColumnsSetting_, hideFooterSetting_);
    layout_ = next;
    if (!preview_) saveLayout(nav.library(), row_.key, next);
    if (worker_ && ready()) {
        layoutPending_ = true;
        turnTarget_ = -1;
        for (auto& b : back_) b.page = -1;
        placeRemoteAgain();
        layoutId_ = worker_->setLayout(next, position_);
    }
    if (nav.systemInk() != wantsSystemInk()) nav.setSystemInk(wantsSystemInk());
}

void ReaderScreen::damageTrimTransition(Rect before, Rect now, Waveform w, Nav& nav) {
    const Rect area = trimPreviewArea();
    std::vector<Rect> edges;
    for (const Rect& r : frameEdges(before, 12))
        if (const Rect c = r.intersected(area); !c.empty()) edges.push_back(c);
    for (const Rect& r : frameEdges(now, 12))
        if (const Rect c = r.intersected(area); !c.empty()) edges.push_back(c);
    mergeEdges(edges);
    for (const Rect& r : edges) nav.damage(r, w);
}

void ReaderScreen::beginTrimDrag(Point start, Point cur, Nav& nav) {
    trimDrag_ = hitTestTrimHandle(start);
    trimDragStart_ = start;
    trimDragX0_ = trimX0_;
    trimDragY0_ = trimY0_;
    trimDragX1_ = trimX1_;
    trimDragY1_ = trimY1_;
    trimLastDrawMs_ = 0;
    moveTrimDrag(cur, nav);
}

void ReaderScreen::applyTrimDragDelta(Point cur) {
    const Rect pb = trimPageRect();
    const float dx = static_cast<float>(cur.x - trimDragStart_.x) / std::max(1, pb.w);
    const float dy = static_cast<float>(cur.y - trimDragStart_.y) / std::max(1, pb.h);
    switch (trimDrag_) {
        case TrimHandle::Left:
            trimX0_ = std::clamp(trimDragX0_ + dx, 0.0f, trimDragX1_ - kMinTrimFrac);
            break;
        case TrimHandle::Right:
            trimX1_ = std::clamp(trimDragX1_ + dx, trimDragX0_ + kMinTrimFrac, 1.0f);
            break;
        case TrimHandle::Top:
            trimY0_ = std::clamp(trimDragY0_ + dy, 0.0f, trimDragY1_ - kMinTrimFrac);
            break;
        case TrimHandle::Bottom:
            trimY1_ = std::clamp(trimDragY1_ + dy, trimDragY0_ + kMinTrimFrac, 1.0f);
            break;
        case TrimHandle::TopLeft:
            trimX0_ = std::clamp(trimDragX0_ + dx, 0.0f, trimDragX1_ - kMinTrimFrac);
            trimY0_ = std::clamp(trimDragY0_ + dy, 0.0f, trimDragY1_ - kMinTrimFrac);
            break;
        case TrimHandle::TopRight:
            trimX1_ = std::clamp(trimDragX1_ + dx, trimDragX0_ + kMinTrimFrac, 1.0f);
            trimY0_ = std::clamp(trimDragY0_ + dy, 0.0f, trimDragY1_ - kMinTrimFrac);
            break;
        case TrimHandle::BottomLeft:
            trimX0_ = std::clamp(trimDragX0_ + dx, 0.0f, trimDragX1_ - kMinTrimFrac);
            trimY1_ = std::clamp(trimDragY1_ + dy, trimDragY0_ + kMinTrimFrac, 1.0f);
            break;
        case TrimHandle::BottomRight:
            trimX1_ = std::clamp(trimDragX1_ + dx, trimDragX0_ + kMinTrimFrac, 1.0f);
            trimY1_ = std::clamp(trimDragY1_ + dy, trimDragY0_ + kMinTrimFrac, 1.0f);
            break;
        case TrimHandle::Move: {
            const float bw = trimDragX1_ - trimDragX0_;
            const float bh = trimDragY1_ - trimDragY0_;
            trimX0_ = std::clamp(trimDragX0_ + dx, 0.0f, 1.0f - bw);
            trimY0_ = std::clamp(trimDragY0_ + dy, 0.0f, 1.0f - bh);
            trimX1_ = trimX0_ + bw;
            trimY1_ = trimY0_ + bh;
            break;
        }
        case TrimHandle::None:
            break;
    }
}

void ReaderScreen::moveTrimDrag(Point cur, Nav& nav) {
    if (trimDrag_ == TrimHandle::None) return;
    applyTrimDragDelta(cur);
    const int64_t now = nav.nowMs();
    if (now > 0 && trimLastDrawMs_ > 0 && now - trimLastDrawMs_ < kAreaFrameMs) {
        nav.wakeAt(trimLastDrawMs_ + kAreaFrameMs);
        return;
    }
    flushTrimMove(nav);
}

void ReaderScreen::flushTrimMove(Nav& nav) {
    const Rect before = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
    trimDrawnX0_ = trimX0_;
    trimDrawnY0_ = trimY0_;
    trimDrawnX1_ = trimX1_;
    trimDrawnY1_ = trimY1_;
    trimLastDrawMs_ = nav.nowMs();
    const Rect now = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
    if (now == before) return;
    damageTrimTransition(before, now, Waveform::Fast, nav);
}

void ReaderScreen::endTrimDrag(Point cur, Nav& nav) {
    if (trimDrag_ == TrimHandle::None) return;
    const Rect before = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
    applyTrimDragDelta(cur);
    trimDrawnX0_ = trimX0_;
    trimDrawnY0_ = trimY0_;
    trimDrawnX1_ = trimX1_;
    trimDrawnY1_ = trimY1_;
    trimDrag_ = TrimHandle::None;
    const Rect now = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
    damageTrimTransition(before, now, Waveform::Ui, nav);
}

void ReaderScreen::drawTrimOverlay(cairo_t* cr) const {
    const Rect area = trimPreviewArea();
    if (!trimWaitingPage_) {
        cairo_save(cr);
        cairo_rectangle(cr, area.x, area.y, area.w, area.h);
        cairo_clip(cr);

        const Rect pb = trimPageRect();
        if (pb != area) {
            gray(cr, kRule);
            cairo_set_line_width(cr, 2);
            cairo_rectangle(cr, pb.x + 1, pb.y + 1, std::max(1, pb.w - 2), std::max(1, pb.h - 2));
            cairo_stroke(cr);
        }

        const Rect raw = trimBoxScreenRectFor(trimDrawnX0_, trimDrawnY0_, trimDrawnX1_, trimDrawnY1_);
        const double x0 = std::clamp(static_cast<double>(raw.x), area.x + 4.0, area.x + area.w - 6.0);
        const double y0 = std::clamp(static_cast<double>(raw.y), area.y + 4.0, area.y + area.h - 6.0);
        const double x1 = std::clamp(static_cast<double>(raw.x + raw.w), x0 + 2.0, area.x + area.w - 4.0);
        const double y1 = std::clamp(static_cast<double>(raw.y + raw.h), y0 + 2.0, area.y + area.h - 4.0);
        const double rw = x1 - x0, rh = y1 - y0;

        // White contrast halo + crisp black frame (readable over white margins and dark scans alike).
        gray(cr, 255);
        cairo_set_line_width(cr, 7);
        cairo_rectangle(cr, x0, y0, rw, rh);
        cairo_stroke(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 3.5);
        cairo_rectangle(cr, x0, y0, rw, rh);
        cairo_stroke(cr);

        // Bold L-shaped corner brackets.
        const double arm = std::min(36.0, std::min(rw, rh) / 3.0);
        auto drawCorners = [&](uint8_t shade, double width) {
            gray(cr, shade);
            cairo_set_line_width(cr, width);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_SQUARE);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_MITER);
            // Top-left
            cairo_move_to(cr, x0, y0 + arm);
            cairo_line_to(cr, x0, y0);
            cairo_line_to(cr, x0 + arm, y0);
            // Top-right
            cairo_move_to(cr, x1 - arm, y0);
            cairo_line_to(cr, x1, y0);
            cairo_line_to(cr, x1, y0 + arm);
            // Bottom-left
            cairo_move_to(cr, x0, y1 - arm);
            cairo_line_to(cr, x0, y1);
            cairo_line_to(cr, x0 + arm, y1);
            // Bottom-right
            cairo_move_to(cr, x1 - arm, y1);
            cairo_line_to(cr, x1, y1);
            cairo_line_to(cr, x1, y1 - arm);
            cairo_stroke(cr);
        };
        drawCorners(255, 11);
        drawCorners(kInk, 7);

        // Centered edge grip pills on all 4 sides.
        auto drawPill = [&](double px, double py, double pw, double ph) {
            roundedRect(cr, px, py, pw, ph, std::min(pw, ph) / 2.0);
            gray(cr, kInk);
            cairo_fill_preserve(cr);
            gray(cr, 255);
            cairo_set_line_width(cr, 2.5);
            cairo_stroke(cr);
        };
        const double hPill = std::min(52.0, std::max(22.0, rw / 4.0));
        const double vPill = std::min(52.0, std::max(22.0, rh / 4.0));
        if (rw >= 2.5 * arm) {
            drawPill((x0 + x1 - hPill) / 2.0, y0 - 5.0, hPill, 10.0);
            drawPill((x0 + x1 - hPill) / 2.0, y1 - 5.0, hPill, 10.0);
        }
        if (rh >= 2.5 * arm) {
            drawPill(x0 - 5.0, (y0 + y1 - vPill) / 2.0, 10.0, vPill);
            drawPill(x1 - 5.0, (y0 + y1 - vPill) / 2.0, 10.0, vPill);
        }
        cairo_restore(cr);
    }

    // Bottom control bar (clean white strip below the preview area).
    const Rect bar = trimBarRect();
    fillRect(cr, bar, 255);
    hRule(cr, bar.y, 0, W(), 190);
    const char* hint = trimWaitingPage_ ? "Preparing page…" : "Drag edges or corners to crop";
    centredText(cr, hint, {kSans, 6.5, 400, false, kSecondary}, {kMargin, bar.y + 12, W() - 2 * kMargin, 36}, Align::Center);
    drawButton(cr, trimCancelRect(), "Cancel", false);
    drawButton(cr, trimAutoRect(), "Auto", false);
    drawButton(cr, trimFullRect(), "Full", false);
    drawButton(cr, trimApplyRect(), "Apply", true);
}

void ReaderScreen::markArea(Nav& nav) {
    closeMenus(nav);
    if (type_ != DocType::Pdf || !ready() || refuseReadOnly(nav, true)) return;
    linkId_ = 0;
    noteArmed_ = false;
    zoomArmed_ = false;
    areaArmed_ = true;
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
    nav.damage(areaBannerRect(), Waveform::Ui);
}

void ReaderScreen::zoomArea(Nav& nav) {
    closeMenus(nav);
    if (type_ != DocType::Pdf || !ready()) return;
    linkId_ = 0;
    noteArmed_ = false;
    areaArmed_ = false;
    zoomArmed_ = true;
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
    nav.damage(areaBannerRect(), Waveform::Ui);
}

void ReaderScreen::beginArea(Point from, Point to, Nav& nav) {
    linkId_ = 0;
    areaDrawing_ = true;
    areaFrom_ = from;
    areaTo_ = areaDrawnTo_ = to;
    areaLastDrawMs_ = nav.nowMs();
    if (areaArmed_ || zoomArmed_) nav.damage(areaBannerRect(), Waveform::Fast);  // the banner gives way to the drawing
    for (const Rect& r : frameEdges(areaRectFor(areaDrawnTo_), 3)) nav.damage(r.intersected(activePageArea()), Waveform::Fast);
}

void ReaderScreen::flushAreaMove(Nav& nav) {
    const Rect before = areaRectFor(areaDrawnTo_);
    areaDrawnTo_ = areaTo_;
    areaLastDrawMs_ = nav.nowMs();
    const Rect now = areaRectFor(areaDrawnTo_);
    if (now == before) return;
    const Rect pa = activePageArea();
    std::vector<Rect> edges;
    for (const Rect& r : frameEdges(before, 3))
        if (const Rect c = r.intersected(pa); !c.empty()) edges.push_back(c);
    for (const Rect& r : frameEdges(now, 3))
        if (const Rect c = r.intersected(pa); !c.empty()) edges.push_back(c);
    mergeEdges(edges);
    for (const Rect& r : edges) nav.damage(r, Waveform::Fast);
}

void ReaderScreen::moveArea(Point to, Nav& nav) {
    if (!areaDrawing_) return;
    areaTo_ = to;
    if (areaTo_.x == areaDrawnTo_.x && areaTo_.y == areaDrawnTo_.y) return;
    const int64_t now = nav.nowMs();
    if (now > 0 && areaLastDrawMs_ > 0 && now - areaLastDrawMs_ < kAreaFrameMs) {
        nav.wakeAt(areaLastDrawMs_ + kAreaFrameMs);
        return;
    }
    flushAreaMove(nav);
}

void ReaderScreen::endArea(Point to, Nav& nav) {
    if (!areaDrawing_) return;
    const Rect drawnBefore = areaRectFor(areaDrawnTo_);
    areaTo_ = areaDrawnTo_ = to;
    const Rect r = areaRectFor(to);
    areaDrawing_ = areaPen_ = false;
    if (r.w < kMinAreaPx || r.h < kMinAreaPx || !worker_ || page_ < 0) {  // a slip: nothing (Mark/Zoom waits on)
        for (const Rect& e : frameEdges(drawnBefore, 3)) nav.damage(e.intersected(activePageArea()), Waveform::Ui);
        if (areaArmed_ || zoomArmed_) nav.damage(areaBannerRect(), Waveform::Ui);
        return;
    }
    if (zoomArmed_) {
        zoomArmed_ = false;
        const bool pendingBefore = layoutPending_;
        zoomToScreenRect(r, nav);
        if (!layoutPending_ && !pendingBefore) {
            for (const Rect& e : frameEdges(drawnBefore, 3)) nav.damage(e.intersected(activePageArea()), Waveform::Ui);
        }
        if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
        return;
    }
    if (r != drawnBefore) {
        for (const Rect& e : frameEdges(drawnBefore, 3)) nav.damage(e.intersected(activePageArea()), Waveform::Fast);
        for (const Rect& e : frameEdges(r, 3)) nav.damage(e.intersected(activePageArea()), Waveform::Fast);
    }
    if (areaArmed_) {
        areaArmed_ = false;
        nav.damage(areaBannerRect(), Waveform::Quality);
    }
    areaSent_[worker_->area(page_, r)] = SentArea{page_, r, colour_, layoutId_};  // framed meanwhile
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
}

void ReaderScreen::dropArea(bool keepNotePopup) {
    areaArmed_ = zoomArmed_ = areaDrawing_ = areaPen_ = noteArmed_ = false;
    if (!keepNotePopup) notePopup_.reset();
    if (selecting_ && !selection_) selecting_ = false;  // a long press still waiting can't start one later
}

void ReaderScreen::cancelArea(Nav& nav) {
    if (areaDrawing_) nav.damage(activePageArea(), Waveform::Quality);
    else if (areaArmed_ || zoomArmed_ || noteArmed_) nav.damage(areaBannerRect(), Waveform::Quality);
    if (notePopup_) nav.damage(notePopup_->rect(), Waveform::Quality);
    notePopup_.reset();
    areaDrawing_ = areaPen_ = areaArmed_ = zoomArmed_ = noteArmed_ = false;
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
}

void ReaderScreen::onArea(const RenderEvent& e, Nav& nav) {
    if (auto n = noteSent_.find(e.requestId); n != noteSent_.end()) {
        const SentNote sent = n->second;
        noteSent_.erase(n);
        if (!e.ink) {
            nav.toast("This note couldn't be saved.");
            return;
        }
        AnnotationRecord a;
        a.parentKey = row_.attachmentKey;
        a.type = "note";
        a.comment = sent.text;
        a.color = sent.colour;
        a.position = e.ink->position;
        a.sortIndex = e.ink->sortIndex;
        a.pageLabel = e.ink->pageLabel;
        plugins::annotationEvent(nav.plugins(), nav.library(), "highlightCreated", nav.library().createAnnotation(a));
        nav.sync().pushSoon();
        refreshHighlights(nav);
        return;
    }
    auto it = areaSent_.find(e.requestId);
    if (it == areaSent_.end()) return;
    const SentArea sent = it->second;
    areaSent_.erase(it);
    if (!e.ink) {
        nav.toast("This area couldn't be saved.");
        nav.damage(activePageArea(), Waveform::Quality);
        return;
    }
    AnnotationRecord a;
    a.parentKey = row_.attachmentKey;
    a.type = "image";
    a.color = sent.colour;
    a.position = e.ink->position;
    a.sortIndex = e.ink->sortIndex;
    a.pageLabel = e.ink->pageLabel;
    const std::string key = nav.library().createAnnotation(a);
    plugins::annotationEvent(nav.plugins(), nav.library(), "highlightCreated", key);
    nav.device().set(kColourKey, sent.colour);
    nav.sync().pushSoon();
    const bool sameLayout = !layoutPending_ && sent.layoutId == layoutId_;
    if (sameLayout) areaSaved_.push_back(SavedArea{key, sent.page, sent.rect, sent.colour});
    refreshHighlights(nav);
    // Its bar, as a new highlight gets one: unless the reader moved on meanwhile.
    if (!sameLayout || sent.page != page_ || editor_ || menus_ || selecting_ || selection_ || note_ || areaDrawing_ ||
        areaArmed_ || noteArmed_ || notePopup_ || turning_ || (result_ && result_->shown()))
        return;
    auto saved = nav.library().annotation(key);
    if (!saved) return;
    editor_ = std::make_unique<AnnotationEditor>(*saved, sent.rect, recentChips(nav.library()));
    newAreaKey_ = key;
    nav.damage(editor_->rect(), Waveform::Ui);
}

// --- Sticky notes ----------------------------------------------------------------------------

void ReaderScreen::addNote(Nav& nav) {
    closeMenus(nav);
    if (type_ != DocType::Pdf || !ready() || refuseReadOnly(nav, true)) return;
    linkId_ = 0;
    areaArmed_ = false;
    zoomArmed_ = false;
    noteArmed_ = true;
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
    nav.damage(areaBannerRect(), Waveform::Ui);
}

void ReaderScreen::placeNote(Point at, Nav& nav) {
    noteArmed_ = false;
    nav.damage(areaBannerRect(), Waveform::Quality);
    if (!worker_ || page_ < 0) return;
    linkId_ = 0;
    notePlace_ = NotePlace{page_, at};
    note_.emplace();
    nav.keyboard().show(KeyboardMode::Handwriting);
    noteBox_ = AnnotationEditor::commentRectAbove(nav.keyboard().bounds());
    nav.damage(noteRect(), Waveform::Ui);
}

void ReaderScreen::saveNote(const std::string& text, Nav& nav) {
    const std::optional<NotePlace> place = notePlace_;
    closeSelection(nav);
    if (!place || !worker_ || text.find_first_not_of(" \t\n") == std::string::npos) return;  // empty: no note
    noteSent_[worker_->note(place->page, place->at)] = SentNote{text, colour_};
    nav.device().set(kColourKey, colour_);
}

// The nearest note whose icon is within ~9 mm of the tap.
const HighlightBox* ReaderScreen::noteNear(Point p) const {
    const HighlightBox* best = nullptr;
    int bestD = kNoteReachPx + 1;
    for (const auto& b : highlights_) {
        if (b.kind != HighlightBox::Kind::Note) continue;
        const Rect r = noteIcon(b.rect);
        const int dx = std::max({r.x - p.x, 0, p.x - (r.x + r.w - 1)});
        const int dy = std::max({r.y - p.y, 0, p.y - (r.y + r.h - 1)});
        if (std::max(dx, dy) < bestD) {
            bestD = std::max(dx, dy);
            best = &b;
        }
    }
    return best;
}

bool ReaderScreen::openNoteAt(Point p, Nav& nav, bool forcePopup) {
    const HighlightBox* best = noteNear(p);
    if (!best) return false;
    auto a = nav.library().annotation(best->annotationKey);
    if (!a) return false;
    if (!forcePopup) {
        if (auto it = scribblePinPages_.find(best->annotationKey); it != scribblePinPages_.end()) {
            const int targetPage = it->second;
            if (scribble_) {
                if (scribble_->goToPage(targetPage)) {
                    nav.damage(Rect{0, 0, W(), H()}, Waveform::Quality);
                    return true;
                }
                closeScribble(nav);
                nav.toast("Scribbles page " + std::to_string(targetPage) + " was deleted.");
            } else if (openScribble(nav, targetPage)) {
                return true;
            } else {
                nav.toast("Scribbles page " + std::to_string(targetPage) + " was deleted.");
            }
        }
    }
    linkId_ = 0;
    notePopup_ = std::make_unique<NotePopup>(*a, noteIcon(best->rect), activePageArea(), recentChips(nav.library(), a->tags),
                                             annotationReadOnly(nav.library(), *a));
    nav.damage(notePopup_->rect(), Waveform::Ui);
    return true;
}

void ReaderScreen::onNotePopup(const Gesture& g, Nav& nav) {
    const NotePopup::Action act = notePopup_->onGesture(g, nav);
    if (act == NotePopup::Action::None) return;
    if (act == NotePopup::Action::Tag) {  // as the bar's chips: at once, on the note
        const std::string key = notePopup_->key();
        const std::string tag = notePopup_->tags().chips()[static_cast<size_t>(notePopup_->tappedChip())];
        const auto tags = setAnnotationTag(nav, key, tag, !notePopup_->tags().isOn(tag));
        if (!tags) return closeNotePopup(nav);
        if (auto now = nav.library().annotation(key)) notePopup_->setNote(*now);
        notePopup_->tags().setOn(*tags);
        nav.damage(notePopup_->tags().rect(), Waveform::Ui);
        nav.sync().pushSoon();
        return;
    }
    if (act == NotePopup::Action::AddTag) {
        notePicking_ = true;
        pickAnnotationTags(
            nav, notePopup_->tags().on(),
            [this, n = &nav, key = notePopup_->key()](const std::string& tag, bool on)
                -> std::optional<std::vector<std::string>> {
                const auto tags = setAnnotationTag(*n, key, tag, on);
                if (tags) n->sync().pushSoon();
                if (!notePopup_ || notePopup_->key() != key) return tags;  // closed meanwhile
                if (!tags) {
                    notePopup_.reset();
                    return std::nullopt;
                }
                if (auto now = n->library().annotation(key)) notePopup_->setNote(*now);
                notePopup_->tags().setChips(recentChips(n->library(), *tags));
                notePopup_->tags().setOn(*tags);
                return tags;
            });
        return;
    }
    const std::string key = notePopup_->key();
    const Rect icon = notePopup_->icon();
    nav.damage(notePopup_->rect(), Waveform::Quality);  // the page under it, without ghosts
    notePopup_.reset();
    if (act == NotePopup::Action::Close) return;
    auto a = nav.library().annotation(key);
    if (!a || a->deletedHere) return;
    editor_ = std::make_unique<AnnotationEditor>(*a, icon);
    if (act == NotePopup::Action::Edit) editor_->editComment(nav);
    else editor_->confirmDelete(nav);
}

void ReaderScreen::closeNotePopup(Nav& nav) {
    if (!notePopup_) return;
    nav.damage(notePopup_->rect(), Waveform::Quality);
    notePopup_.reset();
}

// A new selection's chips: the recent tags, after any tag marked on it that isn't among them
// (one + Tag chose), `first` leading.
std::vector<std::string> ReaderScreen::selectionChips(Nav& nav, const std::string& first) const {
    std::vector<std::string> out;
    auto add = [&](const std::string& t) {
        if (!t.empty() && std::find(out.begin(), out.end(), t) == out.end()) out.push_back(t);
    };
    add(first);
    const std::vector<std::string> recent = nav.library().recentAnnotationTags();
    for (const auto& t : selTags_)
        if (std::find(recent.begin(), recent.end(), t) == recent.end()) add(t);
    for (const auto& t : recent) add(t);
    if (out.size() > TagRow::kChips) out.resize(TagRow::kChips);
    return out;
}

// --- Handwriting -----------------------------------------------------------------------------

bool ReaderScreen::penAllowed() const {
    return worker_ && image_ && !error_ && !menus_ && !trimEditing_ && !selecting_ && !selection_ && !editor_ && !note_ &&
           !areaArmed_ && !zoomArmed_ && !areaDrawing_ && !noteArmed_ && !notePopup_ && !scribble_ &&
           !layoutPending_ && !turning_ && !linkPopup_ && !paletteOpen_ && !(result_ && result_->shown());
}

bool ReaderScreen::wantsSystemInk() const {
    if (scribble_)
        return !menus_ && !scribblePinArmed_ && scribble_->wantsSystemInk() && !eraserNear_ && !buttonHeld_;
    return type_ == DocType::Pdf && effectivePenAction(buttonHeld_) == PenAction::Write && !readOnly_ && penAllowed() &&
           !eraserNear_;
}

void ReaderScreen::setPenWidth(int i, Nav& nav) {
    penWidth_ = std::clamp(i, 0, 2);
    nav.device().set(kPenWidthKey, std::to_string(penWidth_));
    nav.setSystemInkWidth(inkWidthPx());
}

void ReaderScreen::setPenAction(PenAction a, Nav& nav) {
    penAction_ = a;
    const char* v = a == PenAction::Write       ? ""
                  : a == PenAction::Tap         ? "tap"
                  : a == PenAction::Highlight   ? "highlight"
                                                : "underline";
    nav.device().set(kPenModeKey, v);
    if (nav.systemInk() != wantsSystemInk()) nav.setSystemInk(wantsSystemInk());
}

void ReaderScreen::setPenButtonAction(PenAction a, Nav& nav) {
    penButtonAction_ = a;
    const char* v = a == PenAction::Write       ? "write"
                  : a == PenAction::Highlight   ? "highlight"
                  : a == PenAction::Underline   ? "underline"
                                                : "";
    nav.device().set(kPenButtonKey, v);
    if (nav.systemInk() != wantsSystemInk()) nav.setSystemInk(wantsSystemInk());
}

bool ReaderScreen::onPen(const PenEvent& p, Nav& nav) {
    penSeen_ = true;
    lastPenMs_ = nav.nowMs();
    if (palmTap_) {  // a page-turn tap just before the pen came: the hand settling to write
        palmTap_.reset();
        log(LogLevel::Info, "reader: a tap just before the pen taken for the palm (no page turn)");
    }
    // A selection the finger is still holding (or still waiting for the worker to show) when the
    // pen comes: the palm rested on the page before the pen was near. Dropped, so the pen writes.
    // Where there was no text it became an area being drawn (onSelection).
    if (fingerSelecting_ && !penSelecting_ &&
        ((selecting_ && (!selReleased_ || !selection_)) || (areaDrawing_ && !areaPen_ && !areaArmed_))) {
        log(LogLevel::Info, "reader: a selection held when the pen came taken for the palm");
        if (areaDrawing_) cancelArea(nav);
        closeSelection(nav);
        if (nav.systemInk() != wantsSystemInk()) nav.setSystemInk(wantsSystemInk());
    }
    fingerSelecting_ = false;
    if (!penOnKindle_) {
        penOnKindle_ = true;
        nav.device().set(kPenOnKindleKey, "1");
        if (!menus_ && !trimEditing_ && footerVisible()) nav.damage(footerArea(), Waveform::Ui);  // the pen controls come
    }
    const bool eraserNear = p.eraser && p.type != PenEvent::Type::Leave;
    const bool buttonHeld = p.button && p.type != PenEvent::Type::Leave;
    if (eraserNear != eraserNear_ || buttonHeld != buttonHeld_) {
        eraserNear_ = eraserNear;
        buttonHeld_ = buttonHeld;
        if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
    }
    if (trimEditing_) return false;  // stylus drags crop handles and taps bar buttons like a finger
    if (scribble_) {
        scribble_->setAllowFingerDraw(false);
        if (scribblePinArmed_) return false;  // pen tap places the sticky-note pin
        const bool taken = scribble_->onPen(p, nav);
        // Never spam wet-ink IPC on every hover/move sample (120–240 Hz); sync only on stroke transitions.
        if (p.type != PenEvent::Type::Move && p.type != PenEvent::Type::Near) syncScribbleSystemInk(nav);
        return taken;
    }
    const bool lift = p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave;
    if (areaDrawing_ && areaPen_) {  // an area drawn with the pen
        if (!lift) {
            if (p.type == PenEvent::Type::Move) moveArea(p.pos, nav);
            return true;
        }
        // A touch that hardly moved isn't an area: a tap, or held, a long press (text selection).
        const int dx = std::abs(p.pos.x - areaFrom_.x), dy = std::abs(p.pos.y - areaFrom_.y);
        if (dx <= 3 * kTapSlopPx && dy <= 3 * kTapSlopPx) {
            const Point at = areaFrom_;
            const Rect drawnBefore = areaRectFor(areaDrawnTo_);
            const bool held = nav.nowMs() - areaDownMs_ >= GestureConfig{}.longpress_ms;
            areaDrawing_ = areaPen_ = false;
            for (const Rect& r : frameEdges(drawnBefore, 3))
                nav.damage(r.intersected(activePageArea()), Waveform::Ui);
            if (held) {
                onGesture(Gesture{GestureType::LongPress, at, at}, nav);
                onGesture(Gesture{GestureType::LongPressUp, at, at}, nav);
            } else {
                onGesture(Gesture{GestureType::Tap, at, at}, nav);
            }
            if ((areaArmed_ || zoomArmed_) && !areaDrawing_) nav.damage(areaBannerRect(), Waveform::Ui);
            return false;
        }
        endArea(p.pos, nav);
        return false;
    }
    if (penSelecting_) {  // a Highlight/Underline pen stroke: the selection follows the pen
        if (p.type == PenEvent::Type::Move) {
            if (areaDrawing_) moveArea(p.pos, nav);  // no text where it began: an area, as with a finger
            else requestSelection(p.pos);
        }
        if (lift) {
            penSelecting_ = false;
            const bool stationary = std::abs(p.pos.x - selAnchor_.x) <= kTapSlopPx &&
                                    std::abs(p.pos.y - selAnchor_.y) <= kTapSlopPx;
            if (stationary && !areaDrawing_ && annotationNear(selAnchor_)) {
                closeSelection(nav);
                if (!openNoteAt(selAnchor_, nav)) editAt(selAnchor_, nav);
                return true;
            }
            if (areaDrawing_) {
                endArea(p.pos, nav);
            } else if (selecting_) {
                selDragging_ = false;
                selReleased_ = true;
                requestSelection(p.pos);  // its answer saves the highlight/underline (selectionDone)
            }
        }
        return true;
    }
    if (lift && wipeFrom_) {
        nav.damage(footerVisible() && footerArea().contains(*wipeFrom_) ? footerArea() : Rect{0, 0, W(), H()}, Waveform::Ui);
        wipeFrom_.reset();
    }
    if (lift) {
        if (inkDown_) {
            inkDown_ = false;
            // In writing mode the pen only writes (dots included): it never turns into a tap
            // that opens annotations, links, bookmarks, menus, or turns pages.
            if (!inkStroke_.empty()) {
                if (inkPending_.empty()) inkFirstMs_ = inkDownMs_;
                inkPending_.push_back(smoothCapturedStroke(inkStroke_));
            }
            inkStroke_.clear();
            inkLastMs_ = nav.nowMs();
            size_t points = 0;
            for (const auto& s : inkPending_) points += s.size();
            if (inkPending_.size() >= kMaxInkStrokes || points >= kMaxInkPoints ||
                inkLastMs_ - inkFirstMs_ >= kMaxInkSpanMs)
                commitInk();
        }
        if (erasing_) {
            erasing_ = false;
            eraseAlong(eraserPath_, nav);
            eraserPath_.clear();
        }
        return false;
    }
    if (p.type == PenEvent::Type::Near) return false;
    const bool onBanner = (question_ && positionBannerRect().contains(p.pos)) ||
                          (zoomResetShown() && zoomResetHitRect().contains(p.pos)) ||
                          (backPillShown() && backPillHitRect().contains(p.pos)) ||
                          (undoPillShown() && undoPillHitRect().contains(p.pos));
    if (p.type == PenEvent::Type::Down && type_ == DocType::Pdf && activePageArea().contains(p.pos) &&
        !(question_ && positionBannerRect().contains(p.pos))) {
        // Mark/Zoom area on: the pen draws the area (its Cancel is tapped as with a finger). With the
        // side button held the pen is a finger, which draws one the same way.
        if ((areaArmed_ || zoomArmed_) && !p.button && worker_ && image_ && !menus_ && !areaCancelRect().contains(p.pos)) {
            areaPen_ = true;
            areaDownMs_ = nav.nowMs();
            beginArea(p.pos, p.pos, nav);
            return true;
        }
    }
    if (p.type == PenEvent::Type::Down) {
        // Eraser end always erases ink on editable PDF pages, regardless of the assigned pen action.
        if (p.eraser) {
            const bool canErase = type_ == DocType::Pdf && penAllowed() && activePageArea().contains(p.pos) && !onBanner &&
                                  !refuseReadOnly(nav, false);
            if (!canErase) {
                if (nav.systemInk()) wipeFrom_ = p.pos;
                return false;
            }
            erasing_ = true;
            eraserPath_ = {p.pos};
            return true;
        }
        const PenAction act = effectivePenAction(p.button);
        if ((act == PenAction::Highlight || act == PenAction::Underline) && ready() && penAllowed() &&
            activePageArea().contains(p.pos) && !onBanner) {
            startSelection(p.pos, nav);
            selDragging_ = true;  // nothing is saved before the pen lifts
            if ((!readOnly_ && !web_) || previewCanSave())
                selAutoKind_ = act == PenAction::Underline ? "underline" : "highlight";
            penSelecting_ = true;
            return true;
        }
        // Write (PDF only); Tap (or Write on EPUB / over UI banners / read-only): the pen acts like a finger.
        const bool wantWrite = act == PenAction::Write && type_ == DocType::Pdf;
        const bool readOnly = wantWrite && penAllowed() && activePageArea().contains(p.pos) && !onBanner &&
                              refuseReadOnly(nav, false);
        if (!wantWrite || !penAllowed() || !activePageArea().contains(p.pos) || onBanner || readOnly) {
            if (nav.systemInk()) wipeFrom_ = p.pos;  // the system may have inked it: repaint on lift
            return false;
        }
        if (inkPage_ != page_) commitInk();
        inkPage_ = page_;
        inkDown_ = true;
        inkDownMs_ = nav.nowMs();
        inkStroke_ = {p.pos};
        const Rect r{p.pos.x - inkWidthPx(), p.pos.y - inkWidthPx(), 2 * inkWidthPx() + 1, 2 * inkWidthPx() + 1};
        if (!nav.systemInk())  // the system's wet ink already shows the line
            nav.paintNow(r.intersected(activePageArea()), Waveform::Ink,
                     [&](cairo_t* cr) { strokePaths(cr, {{p.pos}}, inkWidthPx(), inkRgb(inkColour_)); });
        return true;
    }
    // Move.
    if (erasing_) {
        if (eraserPath_.empty() || std::abs(eraserPath_.back().x - p.pos.x) + std::abs(eraserPath_.back().y - p.pos.y) >= 4)
            eraserPath_.push_back(p.pos);
        return true;
    }
    if (!inkDown_ || inkStroke_.empty()) return false;
    const Point a = inkStroke_.back(), b = p.pos;
    if (std::abs(a.x - b.x) + std::abs(a.y - b.y) < 2) return true;
    inkStroke_.push_back(b);
    if (nav.systemInk()) return true;
    const int pad = inkWidthPx() + 1;
    const Rect r{std::min(a.x, b.x) - pad, std::min(a.y, b.y) - pad, std::abs(a.x - b.x) + 2 * pad + 1,
                 std::abs(a.y - b.y) + 2 * pad + 1};
    nav.paintNow(r.intersected(activePageArea()), Waveform::Ink,
                 [&](cairo_t* cr) { strokePaths(cr, {{a, b}}, inkWidthPx(), inkRgb(inkColour_)); });
    return true;
}

void ReaderScreen::commitInk() {
    if (inkPending_.empty() || !worker_ || inkPage_ < 0) return;
    const int width = inkWidthPx();
    const uint64_t id = worker_->ink(inkPage_, inkPending_, width);
    inkSent_[id] = SentInk{inkPage_, std::move(inkPending_), false, inkColour_, ++inkSeq_, width, layoutId_};
    inkPending_.clear();
}

void ReaderScreen::flushInk(Nav& nav, int64_t timeoutMs) {
    commitInk();
    if (inkFlushGaveUp_) timeoutMs = 0;
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeoutMs);
    // Areas and notes just made are placed by the worker too: lost the same way if not waited for.
    auto waiting = [&] { return inkSent_.size() + areaSent_.size() + noteSent_.size(); };
    pumpEvents(nav, false);
    while (waiting() > 0 && clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        pumpEvents(nav, false);  // the Ink and Area answers make the annotations
    }
    if (waiting() > 0) {
        inkFlushGaveUp_ = true;  // the close's second flush doesn't wait again
        // Each kind lost is told once: a later flush can lose a kind the first didn't.
        if (!inkSent_.empty() && !toldInkLost_) {
            toldInkLost_ = true;
            log(LogLevel::Warn, "reader: handwriting not placed in time, %zu request(s) lost", inkSent_.size());
            nav.toast("Some handwriting couldn't be saved.");
        }
        if ((!areaSent_.empty() || !noteSent_.empty()) && !toldAreaLost_) {
            toldAreaLost_ = true;
            log(LogLevel::Warn, "reader: areas or notes not placed in time, %zu request(s) lost", areaSent_.size() + noteSent_.size());
            nav.toast("An area or note couldn't be saved.");  // as onArea's failures
        }
    }
}

void ReaderScreen::onInk(const RenderEvent& e, Nav& nav) {
    auto it = inkSent_.find(e.requestId);
    if (it == inkSent_.end()) return;
    SentInk sent = std::move(it->second);
    inkSent_.erase(it);
    if (sent.paths.empty()) return;  // all of it erased while it was being placed
    if (sent.erased) {               // placed with strokes since erased: place what is left
        if (sent.layoutId != layoutId_) return;  // screen coordinates belong to a stale layout
        const uint64_t id = worker_->ink(sent.page, sent.paths, sent.widthPx);
        inkSent_[id] = SentInk{sent.page, std::move(sent.paths), false, sent.colour, sent.seq, sent.widthPx, sent.layoutId};
        return;
    }
    if (!e.ink) {
        nav.toast("This handwriting couldn't be saved.");
        nav.damage(activePageArea(), Waveform::Quality);
        return;
    }
    AnnotationRecord a;
    a.parentKey = row_.attachmentKey;
    a.type = "ink";
    a.color = sent.colour;
    a.position = e.ink->position;
    a.sortIndex = e.ink->sortIndex;
    a.pageLabel = e.ink->pageLabel;
    const std::string key = nav.library().createAnnotation(a);
    plugins::annotationEvent(nav.plugins(), nav.library(), "highlightCreated", key);
    nav.sync().pushSoon();
    inkUndo_.push_back(UndoInk{key, sent.page, sent.seq});
    inkSaved_.push_back(SavedInk{key, sent.page, std::move(sent.paths), sent.colour, sent.widthPx});
    refreshHighlights(nav);
}

// The eraser end takes away the strokes it crosses, one by one: strokes not saved yet at once;
// a saved ink annotation loses those strokes (rewritten without them), and is deleted when none
// is left, unless it carries a comment or tags (then Notes is the place to delete it).
void ReaderScreen::eraseAlong(const std::vector<Point>& path, Nav& nav) {
    if (path.empty()) return;
    // A quick swipe leaves samples far apart: test the line between them too, every few pixels.
    std::vector<Point> probe{path.front()};
    for (size_t i = 1; i < path.size(); ++i) {
        const Point a = path[i - 1], b = path[i];
        const int steps = std::max(1, (std::abs(b.x - a.x) + std::abs(b.y - a.y)) / 4);
        for (int k = 1; k <= steps; ++k)
            probe.push_back({a.x + (b.x - a.x) * k / steps, a.y + (b.y - a.y) * k / steps});
    }
    const double radius = inkWidthPx() / 2.0 + 12;
    auto nearPts = [&](const std::vector<Point>& p, double r) { return pathNear(p, probe, r); };
    auto nearVec = [&](const std::vector<StrokeVec2>& p, double r) { return pathNear(p, probe, r); };
    bool changed = false;

    if (inkPage_ == page_) {
        const size_t before = inkPending_.size();
        inkPending_.erase(std::remove_if(inkPending_.begin(), inkPending_.end(), [&](const auto& p) { return nearVec(p, radius); }),
                          inkPending_.end());
        changed |= inkPending_.size() != before;
    }
    for (auto& [id, sent] : inkSent_) {
        if (sent.page != page_) continue;
        const size_t n = sent.paths.size();
        sent.paths.erase(std::remove_if(sent.paths.begin(), sent.paths.end(), [&](const auto& p) { return nearVec(p, radius); }),
                         sent.paths.end());
        if (sent.paths.size() != n) sent.erased = changed = true;
    }

    // Saved annotations: which of their strokes the eraser crossed (by stroke index, the order
    // of annotationPosition.paths). The page's drawing if it has them yet, else the strokes kept
    // since saving.
    std::map<std::string, std::pair<std::set<size_t>, size_t>> hits;  // key -> (crossed, strokes)
    std::set<std::string> onPage;
    for (const auto& b : highlights_) {
        if (b.kind != HighlightBox::Kind::Ink) continue;
        onPage.insert(b.annotationKey);
        for (size_t i = 0; i < b.paths.size(); ++i)
            if (nearPts(b.paths[i], b.strokePx / 2.0 + 12)) {
                auto& h = hits[b.annotationKey];
                h.first.insert(i);
                h.second = b.paths.size();
            }
    }
    for (const auto& s : inkSaved_) {
        if (s.page != page_ || onPage.count(s.key)) continue;
        for (size_t i = 0; i < s.paths.size(); ++i)
            if (nearVec(s.paths[i], radius)) {
                auto& h = hits[s.key];
                h.first.insert(i);
                h.second = s.paths.size();
            }
    }
    bool saved = false;
    for (const auto& [key, h] : hits) {
        auto rec = nav.library().annotation(key);
        if (!rec || rec->deletedHere) continue;
        if (!nav.library().annotationEditable(*rec)) continue;  // another member's ink (or a read-only group's): theirs
        const auto& [crossed, strokes] = h;
        if (crossed.size() < strokes) {
            nlohmann::json pos = nlohmann::json::parse(rec->position, nullptr, false);
            if (pos.is_discarded() || !pos.contains("paths") || pos["paths"].size() != strokes) continue;
            nlohmann::json kept = nlohmann::json::array();
            for (size_t i = 0; i < strokes; ++i)
                if (!crossed.count(i)) kept.push_back(pos["paths"][i]);
            pos["paths"] = kept;
            rec->position = pos.dump();
            if (!nav.library().editAnnotation(*rec)) continue;
            plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", key);
        } else if (!rec->comment.empty() || !rec->tags.empty()) {
            nav.toast("This handwriting has a comment or tags: delete it in Notes.");
            continue;
        } else {
            const bool told = nav.plugins().listening();
            const plugins::AnnotationRef ref = told ? plugins::annotationRef(nav.library(), *rec) : plugins::AnnotationRef{};
            if (!nav.library().deleteAnnotation(key)) continue;
            if (told) plugins::annotationDeleted(nav.plugins(), ref);
        }
        saved = true;
        // Shown at once: those strokes off the page's drawing and the kept strokes.
        for (auto& b : highlights_)
            if (b.annotationKey == key) {
                std::vector<std::vector<Point>> left;
                std::vector<std::vector<StrokeVec2>> leftSmooth;
                const bool hasSmooth = b.smoothPaths.size() == b.paths.size();
                for (size_t i = 0; i < b.paths.size(); ++i)
                    if (!crossed.count(i)) {
                        left.push_back(b.paths[i]);
                        if (hasSmooth) leftSmooth.push_back(b.smoothPaths[i]);
                    }
                b.paths = std::move(left);
                if (hasSmooth) b.smoothPaths = std::move(leftSmooth);
            }
        for (auto& s : inkSaved_)
            if (s.key == key) {
                std::vector<std::vector<StrokeVec2>> left;
                for (size_t i = 0; i < s.paths.size(); ++i)
                    if (!crossed.count(i)) left.push_back(s.paths[i]);
                s.paths = std::move(left);
            }
    }
    if (saved) {
        highlights_.erase(std::remove_if(highlights_.begin(), highlights_.end(),
                                         [](const HighlightBox& b) { return b.kind == HighlightBox::Kind::Ink && b.paths.empty(); }),
                          highlights_.end());
        nav.sync().pushSoon();
        refreshHighlights(nav);
        changed = true;
    }
    if (changed) nav.damage(activePageArea(), Waveform::Quality);
}

// --- Scratchpad drawer (Scribbles.pdf) -------------------------------------------------------

struct ReaderScreen::ScribbleLoad {
    enum class Status { Ok, NeedsDownload, Unreadable };
    Status status = Status::Ok;
    ScribbleDoc doc;
};

ReaderScreen::ScribbleLoad ReaderScreen::loadScribbleDoc(Nav& nav) {
    if (auto rec = nav.library().scribbleDoc(row_.key); rec && !rec->json.empty()) {
        scribbleAttKey_ = rec->attachmentKey;
        if (auto parsed = parseScribbleDoc(rec->json)) return {ScribbleLoad::Status::Ok, std::move(*parsed)};
    }
    if (auto att = nav.library().scribbleAttachmentFor(row_.key)) {
        scribbleAttKey_ = att->key;
        if (att->state == AttachmentRecord::State::Local && !att->localPath.empty()) {
            std::ifstream in(att->localPath, std::ios::binary);
            if (in) {
                std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (auto parsed = decodeScribblePdf(bytes)) {
                    nav.library().saveScribbleDoc(row_.key, att->key, att->lib, serializeScribbleDoc(*parsed), false,
                                                  nav.nowMs());
                    return {ScribbleLoad::Status::Ok, std::move(*parsed)};
                }
                // Local Scribbles.pdf exists on disk but couldn't be decoded: refuse to open a
                // blank doc over it so we never overwrite or trash the user's file.
                return {ScribbleLoad::Status::Unreadable, {}};
            }
        }
        // Remote Scribbles.pdf exists in Zotero but isn't downloaded locally yet: download it
        // first instead of opening a blank scratchpad over it (unless the server explicitly
        // confirmed no file exists for an empty-md5 attachment item).
        if (!att->md5.empty() || scribbleServerEmptyKey_ != att->key) {
            return {ScribbleLoad::Status::NeedsDownload, {}};
        }
    }
    ScribbleDoc doc;
    ScribblePage first;
    first.size = scribblePageSizeFromInt(loadSettings(nav.library(), nav.device()).scribblePageSize);
    doc.pages.push_back(std::move(first));
    return {ScribbleLoad::Status::Ok, std::move(doc)};
}

namespace {
bool scribbleHasContent(const ScribbleDoc& d) {
    return d.pages.size() > 1 || (!d.pages.empty() && !d.pages[0].strokes.empty());
}
}  // namespace

void ReaderScreen::refreshScribbleMeta(Nav& nav) {
    if (type_ != DocType::Pdf || web_ || preview_) return;
    if (scribble_) {
        scribblePageCount_ = scribble_->hasContent() ? scribble_->pageCount() : 0;
        return;
    }
    if (auto rec = nav.library().scribbleDoc(row_.key); rec && !rec->json.empty()) {
        scribbleAttKey_ = rec->attachmentKey;
        if (auto parsed = parseScribbleDoc(rec->json)) {
            scribblePageCount_ = scribbleHasContent(*parsed) ? static_cast<int>(parsed->pages.size()) : 0;
            return;
        }
    }
    if (auto att = nav.library().scribbleAttachmentFor(row_.key)) {
        scribbleAttKey_ = att->key;
        if (att->state == AttachmentRecord::State::Local && !att->localPath.empty()) {
            std::ifstream in(att->localPath, std::ios::binary);
            if (in) {
                std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                if (auto parsed = decodeScribblePdf(bytes)) {
                    nav.library().saveScribbleDoc(row_.key, att->key, att->lib, serializeScribbleDoc(*parsed), false,
                                                  nav.nowMs());
                    scribblePageCount_ = scribbleHasContent(*parsed) ? static_cast<int>(parsed->pages.size()) : 0;
                    return;
                }
            }
            scribblePageCount_ = 0;
            return;
        }
        // Remote Scribbles.pdf known to exist even before download finishes.
        if (scribblePageCount_ == 0) scribblePageCount_ = 1;
        return;
    }
    scribbleAttKey_.clear();
    scribblePageCount_ = 0;
}

void ReaderScreen::syncScribbleSystemInk(Nav& nav) {
    if (scribble_) {
        nav.setSystemInkRect(scribble_->pageSheetRect());
        nav.setSystemInkWidth(scribble_->systemInkWidthPx());
    } else {
        nav.setSystemInkRect({});
        nav.setSystemInkWidth(inkWidthPx());
    }
    if (nav.systemInk()) nav.setSystemInk(wantsSystemInk());
}

std::string ReaderScreen::scribblePinSummary(int page1Based) const {
    auto it = scribblePinsByPage_.find(page1Based);
    if (it == scribblePinsByPage_.end() || it->second.empty()) return "Not pinned on paper";
    std::string out = "Pinned on p. ";
    for (size_t i = 0; i < it->second.size(); ++i) {
        if (i) out += ", ";
        out += it->second[i];
    }
    return out;
}

bool ReaderScreen::openScribble(Nav& nav, int page1Based) {
    if (type_ != DocType::Pdf || web_ || preview_ || !ready()) return false;
    if (refuseReadOnly(nav, true)) return false;
    {
        const auto att = nav.library().attachment(row_.attachmentKey);
        const int64_t lib = att ? att->lib : row_.lib;
        if (lib != kMyLibrary && !nav.library().libraryFilesEditable(lib)) {
            nav.toast("This group library doesn't allow file edits.");
            return false;
        }
    }
    commitInk();
    if (menus_) closeMenus(nav);
    if (editor_) closeEditor(nav);
    if (selection_ || selecting_ || note_) closeSelection(nav);
    if (paletteOpen_) paletteOpen_ = false;
    cancelArea(nav);

    ScribbleLoad loaded = loadScribbleDoc(nav);
    if (loaded.status == ScribbleLoad::Status::NeedsDownload) {
        scribblePendingOpen_ = true;
        scribblePendingPage_ = page1Based;
        nav.sync().openBook(row_.key, row_.attachmentKey);
        nav.toast("Downloading Scribbles.pdf\xe2\x80\xa6");
        return false;
    }
    if (loaded.status == ScribbleLoad::Status::Unreadable) {
        nav.toast("Couldn't read Scribbles.pdf (kept safe, not overwritten).");
        return false;
    }
    scribblePendingOpen_ = false;
    scribblePendingPage_ = 0;
    ScribbleDoc doc = std::move(loaded.doc);
    if (page1Based > 0 && page1Based > static_cast<int>(doc.pages.size())) return false;

    ScribbleDrawer::Callbacks cb;
    cb.save = [this, n = &nav](const ScribbleDoc& d, bool dirty) {
        if (!scribbleHasContent(d)) {
            scribblePageCount_ = 0;
            return;
        }
        const auto att = n->library().attachment(row_.attachmentKey);
        const int64_t lib = att ? att->lib : row_.lib;
        if (scribbleAttKey_.empty()) scribbleAttKey_ = n->library().ensureScribbleAttachmentKey(row_.key, lib);
        n->library().saveScribbleDoc(row_.key, scribbleAttKey_, lib, serializeScribbleDoc(d), dirty, n->nowMs());
        scribblePageCount_ = static_cast<int>(d.pages.size());
        if (dirty && loadSettings(n->library(), n->device()).scribbleSyncMode == 1) n->sync().pushSoon();
    };
    cb.countPinRefs = [this, n = &nav](int page) -> std::pair<int, int> {
        int onThis = 0, after = 0;
        for (const auto& a : pageAnnotations(n->library(), row_.attachmentKey)) {
            if (a.type != "note") continue;
            auto ref = parseScribblePinComment(a.comment);
            if (!ref) continue;
            if (!scribbleAttKey_.empty() && ref->attachmentKey != scribbleAttKey_) continue;
            if (ref->page == page) ++onThis;
            else if (ref->page > page) ++after;
        }
        return {onThis, after};
    };
    cb.onPageDeleted = [this, n = &nav](int deletedPage, bool adjustPins) {
        if (!adjustPins) return;
        bool changed = false;
        for (auto a : pageAnnotations(n->library(), row_.attachmentKey)) {
            if (a.type != "note") continue;
            auto ref = parseScribblePinComment(a.comment);
            if (!ref) continue;
            if (!scribbleAttKey_.empty() && ref->attachmentKey != scribbleAttKey_) continue;
            if (ref->page == deletedPage) {
                changed |= n->library().deleteAnnotation(a.key);
            } else if (ref->page > deletedPage) {
                a.comment = updateScribblePinComment(a.comment, ref->page - 1);
                changed |= n->library().editAnnotation(a);
            }
        }
        if (changed) {
            refreshHighlights(*n);
            n->sync().pushSoon();
        }
    };
    cb.onDeletedAll = [this, n = &nav]() {
        n->library().deleteScribbleDoc(row_.key);
        scribbleAttKey_.clear();
        scribblePageCount_ = 0;
        if (loadSettings(n->library(), n->device()).scribbleSyncMode != 2) n->sync().pushSoon();
    };
    cb.onDefaultSizeChanged = [n = &nav](ScribblePageSize sz) {
        AppSettings s = loadSettings(n->library(), n->device());
        s.scribblePageSize = static_cast<int>(sz);
        saveSettings(n->library(), n->device(), s);
    };
    cb.onSideButtonChanged = [n = &nav](ScribbleDrawer::Tool t) {
        const char* v = t == ScribbleDrawer::Tool::Highlighter ? "highlighter"
                      : t == ScribbleDrawer::Tool::Marker      ? "marker"
                      : t == ScribbleDrawer::Tool::Pen         ? "pen"
                                                               : "eraser";
        n->device().set("scribblePenButton", v);
    };

    // On pen-enabled Kindles (and all Scribe models >= 1800 px), only the stylus draws so resting
    // hands or fingers never leave stray lines on the scratchpad.
    const bool allowFingerDraw = !penOnKindle_ && std::max(W(), H()) < 1800;
    const ScribblePageSize defaultSize = scribblePageSizeFromInt(loadSettings(nav.library(), nav.device()).scribblePageSize);
    const std::string sbStr = nav.device().get("scribblePenButton").value_or("");
    const ScribbleDrawer::Tool sideButton = sbStr == "highlighter" ? ScribbleDrawer::Tool::Highlighter
                                          : sbStr == "marker"      ? ScribbleDrawer::Tool::Marker
                                          : sbStr == "pen"         ? ScribbleDrawer::Tool::Pen
                                                                   : ScribbleDrawer::Tool::Eraser;
    scribble_ = std::make_unique<ScribbleDrawer>(std::move(doc), std::move(cb), colorOn_, allowFingerDraw, defaultSize,
                                                 sideButton);
    if (page1Based > 0) scribble_->goToPage(page1Based);
    scribblePinArmed_ = false;
    scribbleSlice_ = 0;
    scribblePageCount_ = scribble_->hasContent() ? scribble_->pageCount() : 0;
    syncScribbleSystemInk(nav);
    nav.damage(Rect{0, 0, W(), H()}, Waveform::Quality);
    return true;
}

void ReaderScreen::flushScribble() {
    if (scribble_) scribble_->flushPersist();
}

void ReaderScreen::cancelScribbleStroke() {
    if (scribble_) scribble_->cancelStroke();
}

void ReaderScreen::maybePushScribbleOnClose(Nav& nav) {
    if (loadSettings(nav.library(), nav.device()).scribbleSyncMode != 0) return;
    if (auto rec = nav.library().scribbleDoc(row_.key); rec && rec->dirty) nav.sync().pushSoon();
}

void ReaderScreen::closeScribble(Nav& nav) {
    if (!scribble_) return;
    scribble_->cancelStroke();
    scribble_->flushPersist();
    if (!scribble_->hasContent()) {
        // Only clean up an unsynced local-only draft; never silently trash a synced remote Scribbles.pdf.
        if (auto rec = nav.library().scribbleDoc(row_.key);
            rec && rec->createdHere && nav.library().objectVersion(rec->attachmentKey) <= 0) {
            nav.library().deleteScribbleDoc(row_.key);
            scribbleAttKey_.clear();
        }
    } else {
        maybePushScribbleOnClose(nav);
    }
    scribblePinArmed_ = false;
    scribbleSlice_ = 0;
    scribblePageCount_ = scribble_->hasContent() ? scribble_->pageCount() : 0;
    scribble_.reset();
    syncScribbleSystemInk(nav);
    nav.damage(Rect{0, 0, W(), H()}, Waveform::Quality);
}

void ReaderScreen::placeScribblePin(Point at, Nav& nav) {
    scribblePinArmed_ = false;
    if (scribble_) scribble_->setPinArmed(false);
    nav.damage(areaBannerRect(), Waveform::Quality);
    if (!worker_ || page_ < 0) return;
    if (scribble_ && !scribble_->hasContent()) {
        nav.toast("Draw something before pinning.");
        syncScribbleSystemInk(nav);
        nav.damage(scribble_->barRect(), Waveform::Ui);
        return;
    }
    const auto att = nav.library().attachment(row_.attachmentKey);
    const int64_t lib = att ? att->lib : row_.lib;
    if (scribbleAttKey_.empty()) scribbleAttKey_ = nav.library().ensureScribbleAttachmentKey(row_.key, lib);
    if (scribble_) {
        nav.library().saveScribbleDoc(row_.key, scribbleAttKey_, lib, serializeScribbleDoc(scribble_->doc()), true,
                                      nav.nowMs());
        scribblePageCount_ = scribble_->pageCount();
    }
    const int p = scribble_ ? scribble_->currentPage1Based() : 1;
    const Point pageAt{at.x, at.y + scribblePanY()};
    noteSent_[worker_->note(page_, pageAt)] = SentNote{scribblePinComment(scribbleAttKey_, p), colour_};
    nav.toast("Pinned to Scribbles p. " + std::to_string(p));
    syncScribbleSystemInk(nav);
    if (scribble_) nav.damage(scribble_->barRect(), Waveform::Ui);
}

}  // namespace zk
