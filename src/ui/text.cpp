#include "ui/text.h"
#include "ui/text_field.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <tuple>

#include <fontconfig/fontconfig.h>
#include <pango/pangocairo.h>

// Only pango <= 1.26 and cairo <= 1.10 API: that is what the Kindle firmware ships.

namespace zk {

namespace {

constexpr double kDpi = 300.0;

// FreeType/fontconfig font map on every platform, so the desktop renders like the device.
// Recreated after addFontDir: a map caches the font set it was created with.
std::atomic<uint64_t> gFontGen{1};

PangoFontMap*& fontMapSlot() {
    static PangoFontMap* map = nullptr;
    return map;
}

PangoFontMap* fontMap() {
    PangoFontMap*& map = fontMapSlot();
    if (!map) map = pango_cairo_font_map_new_for_font_type(CAIRO_FONT_TYPE_FT);
    return map;
}

struct FontKey {
    std::string family;
    int sizePango;
    int weight;
    bool italic;
    bool operator<(const FontKey& o) const {
        return std::tie(sizePango, weight, italic, family) < std::tie(o.sizePango, o.weight, o.italic, o.family);
    }
};

struct FontDescCache {
    std::map<FontKey, PangoFontDescription*> map;
    ~FontDescCache() {
        for (auto& [k, d] : map) pango_font_description_free(d);
    }
    const PangoFontDescription* get(const TextStyle& style) {
        FontKey key{style.family ? style.family : "", static_cast<int>(style.size_pt * PANGO_SCALE), style.weight, style.italic};
        auto it = map.find(key);
        if (it != map.end()) return it->second;
        PangoFontDescription* desc = pango_font_description_new();
        pango_font_description_set_family(desc, key.family.c_str());
        pango_font_description_set_size(desc, key.sizePango);
        pango_font_description_set_weight(desc, static_cast<PangoWeight>(key.weight));
        pango_font_description_set_style(desc, key.italic ? PANGO_STYLE_ITALIC : PANGO_STYLE_NORMAL);
        map.emplace(std::move(key), desc);
        return desc;
    }
};

const PangoFontDescription* fontDescFor(const TextStyle& style) {
    thread_local FontDescCache cache;
    return cache.get(style);
}

struct Layout {
    PangoContext* ctx = nullptr;
    PangoLayout* layout = nullptr;
    bool hasMatrix = false;
    Layout() = default;
    Layout(PangoContext* c, PangoLayout* l) : ctx(c), layout(l) {}
    Layout(const Layout&) = delete;
    Layout(Layout&& o) noexcept : ctx(o.ctx), layout(o.layout), hasMatrix(o.hasMatrix) { o.ctx = nullptr, o.layout = nullptr; }
    Layout& operator=(Layout&& o) noexcept {
        if (this != &o) {
            if (layout) g_object_unref(layout);
            if (ctx) g_object_unref(ctx);
            ctx = o.ctx;
            layout = o.layout;
            hasMatrix = o.hasMatrix;
            o.ctx = nullptr;
            o.layout = nullptr;
        }
        return *this;
    }
    ~Layout() {
        if (layout) g_object_unref(layout);
        if (ctx) g_object_unref(ctx);
    }
};

void configure(Layout& l, cairo_t* cr, std::string_view utf8, const TextStyle& style, int width,
               int max_lines, Align align) {
    if (cr) {
        pango_cairo_update_context(cr, l.ctx);
        pango_cairo_context_set_resolution(l.ctx, kDpi);
        l.hasMatrix = true;
        pango_layout_context_changed(l.layout);
    } else if (l.hasMatrix) {
        pango_context_set_matrix(l.ctx, nullptr);
        pango_cairo_context_set_font_options(l.ctx, nullptr);
        pango_cairo_context_set_resolution(l.ctx, kDpi);
        l.hasMatrix = false;
        pango_layout_context_changed(l.layout);
    }

    pango_layout_set_font_description(l.layout, fontDescFor(style));
    pango_layout_set_width(l.layout, width * PANGO_SCALE);
    pango_layout_set_wrap(l.layout, PANGO_WRAP_WORD_CHAR);
    if (max_lines > 0) {
        pango_layout_set_height(l.layout, -max_lines);
        pango_layout_set_ellipsize(l.layout, PANGO_ELLIPSIZE_END);
    } else {
        pango_layout_set_height(l.layout, -1);  // Pango's default unset height (0 truncates to 1 line!)
        pango_layout_set_ellipsize(l.layout, PANGO_ELLIPSIZE_NONE);
    }
    pango_layout_set_justify(l.layout, align == Align::Justify ? TRUE : FALSE);
    switch (align) {
        case Align::Left:
        case Align::Justify: pango_layout_set_alignment(l.layout, PANGO_ALIGN_LEFT); break;
        case Align::Center: pango_layout_set_alignment(l.layout, PANGO_ALIGN_CENTER); break;
        case Align::Right: pango_layout_set_alignment(l.layout, PANGO_ALIGN_RIGHT); break;
    }
    // Always clear leftover attributes before plain text (a reused layout may have held markup).
    pango_layout_set_attributes(l.layout, nullptr);
    if (style.markup) pango_layout_set_markup(l.layout, utf8.data(), static_cast<int>(utf8.size()));
    else pango_layout_set_text(l.layout, utf8.data(), static_cast<int>(utf8.size()));
}

long gLayouts = 0;

Layout makeOwnedLayout(cairo_t* cr, std::string_view utf8, const TextStyle& style, int width, int max_lines,
                       Align align) {
    ++gLayouts;
    PangoContext* ctx = pango_font_map_create_context(fontMap());
    pango_cairo_context_set_resolution(ctx, kDpi);
    Layout l{ctx, pango_layout_new(ctx)};
    configure(l, cr, utf8, style, width, max_lines, align);
    return l;
}

// Reusable per-thread PangoContext + PangoLayout: avoids creating/destroying a context and layout
// on every drawText/measureText call (~80–150x per UI repaint on Kindle ARM).
Layout& scratchLayout(cairo_t* cr, std::string_view utf8, const TextStyle& style, int width, int max_lines,
                      Align align) {
    struct Slot {
        uint64_t gen = 0;
        Layout layout;
    };
    thread_local Slot slot;
    const uint64_t gen = gFontGen.load(std::memory_order_acquire);
    if (slot.gen != gen || !slot.layout.layout) {
        PangoContext* ctx = pango_font_map_create_context(fontMap());
        pango_cairo_context_set_resolution(ctx, kDpi);
        slot.layout = Layout{ctx, pango_layout_new(ctx)};
        slot.gen = gen;
    }
    ++gLayouts;
    configure(slot.layout, cr, utf8, style, width, max_lines, align);
    return slot.layout;
}

TextResult resultOf(PangoLayout* layout, std::string_view utf8) {
    TextResult r;
    if (utf8.empty()) return r;
    PangoRectangle logical;
    pango_layout_get_pixel_extents(layout, nullptr, &logical);
    r.width = logical.width;
    r.height = logical.height;
    r.lines = pango_layout_get_line_count(layout);
    r.truncated = pango_layout_is_ellipsized(layout);
    return r;
}

}  // namespace

void addFontDir(const std::string& dir) {
    FcConfigAppFontAddDir(FcConfigGetCurrent(), reinterpret_cast<const FcChar8*>(dir.c_str()));
    // Text drawn before this call created a font map with the old font set: start a new one.
    PangoFontMap*& map = fontMapSlot();
    if (map) {
        g_object_unref(map);  // live contexts keep their own reference
        map = nullptr;
    }
    gFontGen.fetch_add(1, std::memory_order_release);
}

TextResult drawText(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box, int max_lines,
                    Align align) {
    if (utf8.empty()) return {};
    Layout& l = scratchLayout(cr, utf8, style, box.w, max_lines, align);
    // The box height is a limit too: drop lines (ellipsizing the last) until the text fits.
    for (TextResult m = resultOf(l.layout, utf8); m.height > box.h && max_lines > 1; m = resultOf(l.layout, utf8)) {
        max_lines = std::min(max_lines, m.lines) - 1;
        configure(l, cr, utf8, style, box.w, max_lines, align);
    }
    double g = style.gray / 255.0;
    cairo_save(cr);
    cairo_set_source_rgb(cr, g, g, g);
    cairo_move_to(cr, box.x, box.y);
    pango_cairo_show_layout(cr, l.layout);
    cairo_restore(cr);
    cairo_new_path(cr);  // save/restore keeps the path: don't leave a current point behind
    return resultOf(l.layout, utf8);
}

TextResult drawTextCenteredY(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box, Align align) {
    if (utf8.empty()) return {};
    Layout& l = scratchLayout(cr, utf8, style, box.w, 1, align);
    const TextResult r = resultOf(l.layout, utf8);
    const double g = style.gray / 255.0;
    cairo_save(cr);
    cairo_set_source_rgb(cr, g, g, g);
    cairo_move_to(cr, box.x, box.y + (box.h - r.height) / 2);
    pango_cairo_show_layout(cr, l.layout);
    cairo_restore(cr);
    cairo_new_path(cr);
    return r;
}

int firstOfLastLines(std::string_view utf8, const TextStyle& style, int width, int count) {
    if (utf8.empty()) return 0;
    return std::max(0, measureText(utf8, style, width, 0).lines - count);
}

long layoutsMade() { return gLayouts; }

TextResult measureText(std::string_view utf8, const TextStyle& style, int width, int max_lines) {
    if (utf8.empty()) return {};
    Layout& l = scratchLayout(nullptr, utf8, style, width, max_lines, Align::Left);
    return resultOf(l.layout, utf8);
}

namespace {

std::vector<int> topsOf(PangoLayout* layout) {
    std::vector<int> tops;
    PangoLayoutIter* it = pango_layout_get_iter(layout);
    int bottom = 0;
    do {
        PangoRectangle logical;
        pango_layout_iter_get_line_extents(it, nullptr, &logical);
        tops.push_back(PANGO_PIXELS(logical.y));
        bottom = PANGO_PIXELS(logical.y + logical.height);
    } while (pango_layout_iter_next_line(it));
    pango_layout_iter_free(it);
    tops.push_back(bottom);
    return tops;
}

void showLines(cairo_t* cr, PangoLayout* layout, uint8_t gray, Rect box, int first, int count) {
    PangoLayoutIter* it = pango_layout_get_iter(layout);
    double g = gray / 255.0;
    cairo_save(cr);
    cairo_set_source_rgb(cr, g, g, g);
    int top = 0;
    for (int i = 0; i < first + count; ++i) {
        PangoRectangle logical;
        pango_layout_iter_get_line_extents(it, nullptr, &logical);
        if (i == first) top = logical.y;
        if (i >= first) {
            const int baseline = pango_layout_iter_get_baseline(it);
            cairo_move_to(cr, box.x + logical.x / double(PANGO_SCALE), box.y + (baseline - top) / double(PANGO_SCALE));
            pango_cairo_show_layout_line(cr, pango_layout_iter_get_line_readonly(it));
        }
        if (!pango_layout_iter_next_line(it)) break;
    }
    pango_layout_iter_free(it);
    cairo_restore(cr);
    cairo_new_path(cr);
}

}  // namespace

std::vector<int> lineTops(std::string_view utf8, const TextStyle& style, int width) {
    if (utf8.empty()) return {0};
    Layout& l = scratchLayout(nullptr, utf8, style, width, 0, Align::Left);
    return topsOf(l.layout);
}

void drawTextLines(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box, int first, int count,
                   Align align) {
    if (utf8.empty() || count <= 0) return;
    Layout& l = scratchLayout(cr, utf8, style, box.w, 0, align);
    showLines(cr, l.layout, style.gray, box, first, count);
}

KeptText::KeptText(std::string_view utf8, const TextStyle& style, int width, int max_lines, Align align) : gray_(style.gray) {
    if (utf8.empty()) {
        tops_ = {0};
        return;
    }
    // Laid out without a cairo context, as lineTops and measureText are: the plugin screens draw
    // untransformed, so the lines come out as a layout made for the canvas would.
    Layout l = makeOwnedLayout(nullptr, utf8, style, width, max_lines, align);
    tops_ = topsOf(l.layout);
    layout_ = l.layout;
    ctx_ = l.ctx;
    l.layout = nullptr;
    l.ctx = nullptr;
}

KeptText::~KeptText() {
    if (layout_) g_object_unref(layout_);
    if (ctx_) g_object_unref(ctx_);
}

void KeptText::drawLines(cairo_t* cr, Rect box, int first, int count) const {
    if (!layout_ || count <= 0) return;
    showLines(cr, static_cast<PangoLayout*>(layout_), gray_, box, first, count);
}

std::string markupEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += c;
        }
    }
    return out;
}

std::string resolvedFamily(std::string_view utf8, const TextStyle& style) {
    if (utf8.empty()) return {};
    Layout& l = scratchLayout(nullptr, utf8, style, 100000, 1, Align::Left);
    PangoLayoutLine* line = pango_layout_get_line_readonly(l.layout, 0);
    if (!line || !line->runs) return {};
    auto* run = static_cast<PangoGlyphItem*>(line->runs->data);
    PangoFontDescription* desc = pango_font_describe(run->item->analysis.font);
    std::string family = pango_font_description_get_family(desc);
    pango_font_description_free(desc);
    return family;
}

namespace {

size_t advanceUtf8(const std::string& s, int byteIndex, int trailing) {
    size_t idx = std::min(static_cast<size_t>(std::max(0, byteIndex)), s.size());
    for (int i = 0; i < trailing && idx < s.size(); ++i) {
        const char* next = g_utf8_next_char(s.c_str() + idx);
        idx = static_cast<size_t>(next - s.c_str());
    }
    return std::min(idx, s.size());
}

int computeSingleLineScroll(PangoLayout* layout, const TextField& field, Rect box, int& outLogicalW, int& outLogicalH,
                            int& outCaretX) {
    PangoRectangle logical{};
    pango_layout_get_pixel_extents(layout, nullptr, &logical);
    outLogicalW = logical.width;
    outLogicalH = logical.height;
    PangoRectangle strong{};
    pango_layout_get_cursor_pos(layout, static_cast<int>(field.cursor()), &strong, nullptr);
    outCaretX = PANGO_PIXELS(strong.x);
    const int availW = std::max(1, box.w - 6);
    int sx = field.scrollX();
    if (logical.width <= availW) {
        sx = 0;
    } else {
        if (outCaretX < sx) sx = outCaretX;
        if (outCaretX > sx + availW) sx = outCaretX - availW;
        sx = std::clamp(sx, 0, std::max(0, logical.width - availW));
    }
    field.setScrollX(sx);
    return sx;
}

int computeMultiLineFirst(PangoLayout* layout, const TextField& field, const std::vector<int>& tops, int visibleLines) {
    const int totalLines = std::max(1, static_cast<int>(tops.size()) - 1);
    int cursorLine = 0, xPos = 0;
    pango_layout_index_to_line_x(layout, static_cast<int>(field.cursor()), FALSE, &cursorLine, &xPos);
    int fl = field.firstLine();
    if (cursorLine < fl) fl = cursorLine;
    if (cursorLine >= fl + visibleLines) fl = cursorLine - visibleLines + 1;
    fl = std::clamp(fl, 0, std::max(0, totalLines - visibleLines));
    field.setFirstLine(fl);
    return fl;
}

}  // namespace

void drawEditableSingleLine(cairo_t* cr, const TextField& field, const TextStyle& style, Rect box, bool showCursor) {
    const std::string& text = field.text();
    if (text.empty() || box.w <= 0) return;
    Layout& l = scratchLayout(cr, text, style, 20000, 0, Align::Left);
    int lw = 0, lh = 0, caretX = 0;
    const int sx = computeSingleLineScroll(l.layout, field, box, lw, lh, caretX);
    const int y0 = box.y + (box.h - lh) / 2;

    cairo_save(cr);
    cairo_rectangle(cr, box.x, box.y, box.w, box.h);
    cairo_clip(cr);

    const double g = style.gray / 255.0;
    cairo_set_source_rgb(cr, g, g, g);
    cairo_move_to(cr, box.x - sx, y0);
    pango_cairo_show_layout(cr, l.layout);

    if (field.hasSelection()) {
        PangoLayoutLine* line = pango_layout_get_line_readonly(l.layout, 0);
        if (line) {
            int* ranges = nullptr;
            int nRanges = 0;
            pango_layout_line_get_x_ranges(line, static_cast<int>(field.selStart()), static_cast<int>(field.selEnd()),
                                           &ranges, &nRanges);
            for (int r = 0; r < nRanges; ++r) {
                const int rx0 = box.x - sx + PANGO_PIXELS(ranges[2 * r]);
                const int rx1 = box.x - sx + PANGO_PIXELS(ranges[2 * r + 1]);
                const int rw = std::max(2, rx1 - rx0);
                cairo_save(cr);
                cairo_rectangle(cr, rx0, y0, rw, lh);
                cairo_set_source_rgb(cr, 0, 0, 0);
                cairo_fill_preserve(cr);
                cairo_clip(cr);
                cairo_set_source_rgb(cr, 1, 1, 1);
                cairo_move_to(cr, box.x - sx, y0);
                pango_cairo_show_layout(cr, l.layout);
                cairo_restore(cr);
            }
            g_free(ranges);
        }
    } else if (showCursor) {
        cairo_set_source_rgb(cr, g, g, g);
        cairo_rectangle(cr, box.x - sx + caretX, y0 + 2, 3, std::max(8, lh - 4));
        cairo_fill(cr);
    }

    cairo_restore(cr);
    cairo_new_path(cr);
}

size_t hitTestSingleLine(const TextField& field, const TextStyle& style, Rect box, Point p) {
    const std::string& text = field.text();
    if (text.empty() || box.w <= 0) return 0;
    Layout& l = scratchLayout(nullptr, text, style, 20000, 0, Align::Left);
    int lw = 0, lh = 0, caretX = 0;
    const int sx = computeSingleLineScroll(l.layout, field, box, lw, lh, caretX);
    const int lx = (p.x - box.x + sx) * PANGO_SCALE;
    if (lx <= 0) return 0;
    if (lx >= lw * PANGO_SCALE) return text.size();
    int index = 0, trailing = 0;
    pango_layout_xy_to_index(l.layout, lx, 0, &index, &trailing);
    return advanceUtf8(text, index, trailing);
}

void drawEditableMultiLine(cairo_t* cr, const TextField& field, const TextStyle& style, Rect box, int visibleLines,
                           bool showCursor) {
    const std::string& text = field.text();
    if (text.empty() || box.w <= 0 || visibleLines <= 0) return;
    Layout& l = scratchLayout(cr, text, style, box.w, 0, Align::Left);
    const std::vector<int> tops = topsOf(l.layout);
    const int fl = computeMultiLineFirst(l.layout, field, tops, visibleLines);

    cairo_save(cr);
    cairo_rectangle(cr, box.x - 2, box.y - 2, box.w + 6, box.h + 4);
    cairo_clip(cr);

    showLines(cr, l.layout, style.gray, box, fl, visibleLines);

    if (field.hasSelection()) {
        const int selA = static_cast<int>(field.selStart());
        const int selB = static_cast<int>(field.selEnd());
        PangoLayoutIter* it = pango_layout_get_iter(l.layout);
        int topPango = 0;
        for (int i = 0; i < fl + visibleLines; ++i) {
            PangoRectangle logical{};
            pango_layout_iter_get_line_extents(it, nullptr, &logical);
            if (i == fl) topPango = logical.y;
            if (i >= fl) {
                PangoLayoutLine* line = pango_layout_iter_get_line_readonly(it);
                const int lineStart = line->start_index;
                const int lineEnd = lineStart + line->length;
                const int a = std::max(selA, lineStart);
                const int b = std::min(selB, lineEnd);
                if (a < b) {
                    int* ranges = nullptr;
                    int nRanges = 0;
                    pango_layout_line_get_x_ranges(line, a, b, &ranges, &nRanges);
                    const int baseline = pango_layout_iter_get_baseline(it);
                    const int ly = box.y + PANGO_PIXELS(logical.y - topPango);
                    const int lh = std::max(4, PANGO_PIXELS(logical.height));
                    for (int r = 0; r < nRanges; ++r) {
                        const int rx0 = box.x + PANGO_PIXELS(ranges[2 * r]);
                        const int rx1 = box.x + PANGO_PIXELS(ranges[2 * r + 1]);
                        const int rw = std::max(2, rx1 - rx0);
                        cairo_save(cr);
                        cairo_rectangle(cr, rx0, ly, rw, lh);
                        cairo_set_source_rgb(cr, 0, 0, 0);
                        cairo_fill_preserve(cr);
                        cairo_clip(cr);
                        cairo_set_source_rgb(cr, 1, 1, 1);
                        cairo_move_to(cr, box.x + logical.x / double(PANGO_SCALE),
                                      box.y + (baseline - topPango) / double(PANGO_SCALE));
                        pango_cairo_show_layout_line(cr, line);
                        cairo_restore(cr);
                    }
                    g_free(ranges);
                }
            }
            if (!pango_layout_iter_next_line(it)) break;
        }
        pango_layout_iter_free(it);
    } else if (showCursor) {
        PangoRectangle strong{};
        pango_layout_get_cursor_pos(l.layout, static_cast<int>(field.cursor()), &strong, nullptr);
        const int topPx = fl < static_cast<int>(tops.size()) ? tops[static_cast<size_t>(fl)] : 0;
        const int cx = box.x + PANGO_PIXELS(strong.x);
        const int cy = box.y + PANGO_PIXELS(strong.y) - topPx;
        const int ch = std::max(8, PANGO_PIXELS(strong.height));
        const double g = style.gray / 255.0;
        cairo_set_source_rgb(cr, g, g, g);
        cairo_rectangle(cr, cx, cy + 2, 3, std::max(8, ch - 4));
        cairo_fill(cr);
    }

    cairo_restore(cr);
    cairo_new_path(cr);
}

size_t hitTestMultiLine(const TextField& field, const TextStyle& style, Rect box, int visibleLines, Point p) {
    const std::string& text = field.text();
    if (text.empty() || box.w <= 0 || visibleLines <= 0) return 0;
    Layout& l = scratchLayout(nullptr, text, style, box.w, 0, Align::Left);
    const std::vector<int> tops = topsOf(l.layout);
    const int fl = computeMultiLineFirst(l.layout, field, tops, visibleLines);
    const int minY = tops[static_cast<size_t>(fl)];
    const int lastIdx = std::min(static_cast<int>(tops.size()) - 1, fl + visibleLines);
    const int maxY = std::max(minY, tops[static_cast<size_t>(lastIdx)] - 1);
    const int lx = std::max(0, p.x - box.x) * PANGO_SCALE;
    const int ly = std::clamp(minY + (p.y - box.y), minY, maxY) * PANGO_SCALE;
    int index = 0, trailing = 0;
    pango_layout_xy_to_index(l.layout, lx, ly, &index, &trailing);
    return advanceUtf8(text, index, trailing);
}

}  // namespace zk
