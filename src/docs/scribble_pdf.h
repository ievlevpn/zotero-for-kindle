#pragma once
// Vector Scribbles.pdf codec and sticky-note pseudolink helpers.
//
// Each paper has at most one combined vector PDF attachment ("Scribbles.pdf", tagged
// "zk-scribbles"). Every page renders crisp PDF vector paths (built-in Helvetica header,
// optional dot/ruled background, Multiply-blended translucent highlighter behind opaque pen
// and marker ink) and embeds a lossless Flate-compressed JSON stream of the exact strokes so
// any Kindle running zotero-for-kindle can reopen, erase, and edit individual strokes.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace zk {

inline constexpr const char* kScribblesFilename = "Scribbles.pdf";
inline constexpr const char* kScribblesTitle = "Scribbles";
inline constexpr const char* kScribblesTag = "zk-scribbles";

enum class ScribbleTool { Pen, Marker, Highlighter };
enum class ScribbleGrid { Dots, Ruled, Blank };
// Fixed physical page sizes for Scribbles.pdf (0..3 match AppSettings::scribblePageSize).
// Legacy v1 pages without an explicit "size" field default to HalfLetter (612 x 396 pt).
enum class ScribblePageSize { A4 = 0, Letter = 1, A5 = 2, HalfLetter = 3 };

struct ScribblePageDims {
    double widthPt = 595.28;
    double heightPt = 841.89;
    double headerPt = 22.0;
    double dotStepPt = 18.0;
    double ruleStepPt = 24.0;
    double drawHeightPt() const { return heightPt - headerPt; }
    double aspect() const { return drawHeightPt() / widthPt; }
};

ScribblePageDims scribblePageDims(ScribblePageSize size);
const char* scribblePageSizeLabel(ScribblePageSize size);
ScribblePageSize scribblePageSizeFromInt(int v);

struct ScribblePoint {
    float x = 0.0f;  // normalized [0..1] left -> right on fixed page width
    float y = 0.0f;  // normalized [0..1] top -> bottom on fixed page drawable height
};

struct ScribbleStroke {
    ScribbleTool tool = ScribbleTool::Pen;
    std::string color = "#000000";  // "#RRGGBB"
    float width = 2.0f;             // logical stroke width at 1000 px page width
    std::vector<ScribblePoint> pts;
};

struct ScribblePage {
    std::string id;
    ScribbleGrid grid = ScribbleGrid::Dots;
    std::vector<ScribbleStroke> strokes;
    ScribblePageSize size = ScribblePageSize::A4;
    int64_t modifiedMs = 0;  // epoch ms when this page was last edited (0 = unknown/legacy)
};

struct ScribbleDoc {
    int version = 1;
    std::vector<ScribblePage> pages;
};

// Returns the 0-based index of the most recently modified page (or the last non-empty page for legacy docs).
int scribbleLastModifiedPageIndex(const ScribbleDoc&);

// Corner-preserving 1-pass stroke smoothing + Douglas-Peucker simplification in pixel space.
struct ScribbleVec2 {
    double x = 0.0, y = 0.0;
};
struct ScribbleCubic {
    ScribbleVec2 c1, c2, end;
    bool line = false;  // true -> emit straight line to `end` (preserves sharp corners / endpoints)
};
std::vector<ScribbleVec2> smoothStrokePoints(const std::vector<ScribbleVec2>& raw, double dpTolerancePx = 0.45);
// Builds C1-continuous midpoint quadratic->cubic Bézier segments (preserving sharp cusps).
std::vector<ScribbleCubic> buildSmoothStrokePath(const std::vector<ScribbleVec2>& pts);

// JSON round-trip (stored in SQLite scribble_docs and embedded inside Scribbles.pdf).
std::string serializeScribbleDoc(const ScribbleDoc&);
std::optional<ScribbleDoc> parseScribbleDoc(const std::string& json);

// Hand-rolled PDF 1.4 vector writer (Flate-compressed streams, built-in Helvetica, zero embedded
// fonts) and lossless decoder reading the embedded %ZK_SCRIBBLES_V1 JSON stream back out.
std::string encodeScribblePdf(const ScribbleDoc&);
std::optional<ScribbleDoc> decodeScribblePdf(const std::string& pdfBytes);

// Sticky-note pseudolink format:
//   Scribble p. <N>
//   zotero://open-pdf/library/items/<SCRIBBLES_ATT_KEY>?page=<N>
struct ScribbleRef {
    std::string attachmentKey;
    int page = 0;  // 1-based page number inside Scribbles.pdf
};

std::string scribblePinComment(const std::string& scribblesAttKey, int page1Based, const std::string& label = {});
std::optional<ScribbleRef> parseScribblePinComment(const std::string& comment);
// Updates the ?page=<old> URI and matching "Scribble p. <old>" line in `comment` to `newPage1Based`,
// preserving any custom user text around it.
std::string updateScribblePinComment(const std::string& comment, int newPage1Based);

}  // namespace zk
