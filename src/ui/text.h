#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <cairo.h>

#include "core/geometry.h"

namespace zk {

class TextField;

struct TextStyle {
    const char* family;
    double size_pt;
    int weight = 400;  // 400 regular, 500 medium, 700 bold
    bool italic = false;
    uint8_t gray = 0;  // 0 = black ink, 255 = white
    bool markup = false;  // the text is Pango markup (<b>, <i>; escape the rest with markupEscape)
};

enum class Align { Left, Center, Right, Justify };

struct TextResult {
    int width = 0;   // px of the widest line
    int height = 0;  // px of all laid-out lines
    int lines = 0;
    bool truncated = false;  // text was cut and ends with "…"
};

// Registers a directory of font files (fontconfig). Call before drawing text.
void addFontDir(const std::string& dir);

// Lays out `utf8` in box.w at 300 dpi, wraps at word boundaries, keeps at most
// `max_lines` lines and no more than fit in box.h (ellipsis "…" at the end of the last
// one), draws at box.x, box.y.
TextResult drawText(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box, int max_lines,
                    Align align = Align::Left);
// Single-line text vertically centred in `box` using one layout pass (no separate measureText).
TextResult drawTextCenteredY(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box,
                             Align align = Align::Center);

TextResult measureText(std::string_view utf8, const TextStyle& style, int width, int max_lines);
// How many Pango layouts drawText/measureText have made so far (for tests: a bound on a painter's cost).
long layoutsMade();

// Long text page by page: the top of every line of `utf8` laid out `width` wide, and the bottom of
// the last as the final entry ({0} for no text).
std::vector<int> lineTops(std::string_view utf8, const TextStyle& style, int width);
// Draws lines [first, first + count) of `utf8` laid out box.w wide, line `first` at box.y.
// The first of the last `count` lines `utf8` takes at `width` (0 when it fits in `count`): a box that
// shows what is being typed draws from there, so the end of a long text stays in view.
int firstOfLastLines(std::string_view utf8, const TextStyle& style, int width, int count);
void drawTextLines(cairo_t* cr, std::string_view utf8, const TextStyle& style, Rect box, int first, int count,
                   Align align = Align::Left);
// Text laid out once and kept, for long text drawn again and again (a plugin screen's text block):
// its line tops as lineTops gives them, and its lines drawn without laying the text out again.
// `max_lines` > 0 ellipsizes at that many lines, as drawText does; `align` places each line in `width`.
class KeptText {
public:
    KeptText(std::string_view utf8, const TextStyle& style, int width, int max_lines = 0, Align align = Align::Left);
    ~KeptText();
    KeptText(const KeptText&) = delete;
    KeptText& operator=(const KeptText&) = delete;
    const std::vector<int>& tops() const { return tops_; }
    // As drawTextLines: lines [first, first + count) with line `first` at box.y.
    void drawLines(cairo_t* cr, Rect box, int first, int count) const;

private:
    void* layout_ = nullptr;  // PangoLayout
    void* ctx_ = nullptr;     // its PangoContext
    std::vector<int> tops_;
    uint8_t gray_ = 0;
};

// `s` with &, <, >, " and ' escaped for Pango markup.
std::string markupEscape(std::string_view s);

// Family name of the font actually used for the first glyph run of `utf8` (for tests).
std::string resolvedFamily(std::string_view utf8, const TextStyle& style);

// Editable text rendering & hit-testing (caret + inverted selection highlight, UTF-8 safe).
void drawEditableSingleLine(cairo_t* cr, const TextField& field, const TextStyle& style, Rect box, bool showCursor = true);
size_t hitTestSingleLine(const TextField& field, const TextStyle& style, Rect box, Point p);
void drawEditableMultiLine(cairo_t* cr, const TextField& field, const TextStyle& style, Rect box, int visibleLines,
                           bool showCursor = true);
size_t hitTestMultiLine(const TextField& field, const TextStyle& style, Rect box, int visibleLines, Point p);

}  // namespace zk
