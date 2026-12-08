#include "docs/scribble_pdf.h"

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <regex>
#include <sstream>

namespace zk {

namespace {

using nlohmann::json;

const char* sizeName(ScribblePageSize s) {
    switch (s) {
        case ScribblePageSize::A4: return "a4";
        case ScribblePageSize::Letter: return "letter";
        case ScribblePageSize::A5: return "a5";
        case ScribblePageSize::HalfLetter: return "half";
    }
    return "a4";
}

ScribblePageSize parseSize(const std::string& s) {
    if (s == "letter") return ScribblePageSize::Letter;
    if (s == "a5") return ScribblePageSize::A5;
    if (s == "half") return ScribblePageSize::HalfLetter;
    return ScribblePageSize::A4;
}

double vecPointSegDistSq(ScribbleVec2 p, ScribbleVec2 a, ScribbleVec2 b) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    const double len2 = dx * dx + dy * dy;
    if (len2 < 1e-9) return (p.x - a.x) * (p.x - a.x) + (p.y - a.y) * (p.y - a.y);
    const double t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.0, 1.0);
    const double px = a.x + t * dx, py = a.y + t * dy;
    return (p.x - px) * (p.x - px) + (p.y - py) * (p.y - py);
}

void dpSimplifyVec(const std::vector<ScribbleVec2>& pts, size_t a, size_t b, double tolSq, std::vector<bool>& keep) {
    if (b <= a + 1) return;
    double best = -1.0;
    size_t idx = a;
    for (size_t i = a + 1; i < b; ++i) {
        const double d = vecPointSegDistSq(pts[i], pts[a], pts[b]);
        if (d > best) {
            best = d;
            idx = i;
        }
    }
    if (best > tolSq) {
        keep[idx] = true;
        dpSimplifyVec(pts, a, idx, tolSq, keep);
        dpSimplifyVec(pts, idx, b, tolSq, keep);
    }
}

// Cosine of the turning angle between incoming segment (prev->cur) and outgoing (cur->next).
// +1 = straight ahead, 0 = 90° turn, -1 = 180° reversal (sharp cusp).
double turnCosine(ScribbleVec2 prev, ScribbleVec2 cur, ScribbleVec2 next) {
    const double ax = cur.x - prev.x, ay = cur.y - prev.y;
    const double bx = next.x - cur.x, by = next.y - cur.y;
    const double la = std::hypot(ax, ay);
    const double lb = std::hypot(bx, by);
    if (la < 1e-6 || lb < 1e-6) return 1.0;
    return (ax * bx + ay * by) / (la * lb);
}

const char* toolName(ScribbleTool t) {
    switch (t) {
        case ScribbleTool::Pen: return "pen";
        case ScribbleTool::Marker: return "marker";
        case ScribbleTool::Highlighter: return "highlighter";
    }
    return "pen";
}

ScribbleTool parseTool(const std::string& s) {
    if (s == "marker") return ScribbleTool::Marker;
    if (s == "highlighter") return ScribbleTool::Highlighter;
    return ScribbleTool::Pen;
}

const char* gridName(ScribbleGrid g) {
    switch (g) {
        case ScribbleGrid::Dots: return "dots";
        case ScribbleGrid::Ruled: return "ruled";
        case ScribbleGrid::Blank: return "blank";
    }
    return "dots";
}

ScribbleGrid parseGrid(const std::string& s) {
    if (s == "ruled") return ScribbleGrid::Ruled;
    if (s == "blank") return ScribbleGrid::Blank;
    return ScribbleGrid::Dots;
}

void parseHexRgb(const std::string& hex, double& r, double& g, double& b) {
    r = g = b = 0.0;
    if (hex.size() == 7 && hex[0] == '#') {
        unsigned int v = 0;
        if (std::sscanf(hex.c_str() + 1, "%06x", &v) == 1) {
            r = ((v >> 16) & 0xff) / 255.0;
            g = ((v >> 8) & 0xff) / 255.0;
            b = (v & 0xff) / 255.0;
        }
    }
}

std::string flateCompress(const std::string& in) {
    mz_ulong dstLen = mz_compressBound(static_cast<mz_ulong>(in.size()));
    std::string out(dstLen, '\0');
    if (mz_compress2(reinterpret_cast<unsigned char*>(out.data()), &dstLen,
                     reinterpret_cast<const unsigned char*>(in.data()), static_cast<mz_ulong>(in.size()),
                     MZ_BEST_COMPRESSION) != MZ_OK) {
        return {};
    }
    out.resize(dstLen);
    return out;
}

std::optional<std::string> flateDecompress(const unsigned char* data, size_t len) {
    if (!data || len == 0) return std::nullopt;
    size_t cap = std::max<size_t>(len * 4, 4096);
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::string out(cap, '\0');
        mz_ulong outLen = static_cast<mz_ulong>(cap);
        const int rc = mz_uncompress(reinterpret_cast<unsigned char*>(out.data()), &outLen, data, static_cast<mz_ulong>(len));
        if (rc == MZ_OK) {
            out.resize(outLen);
            return out;
        }
        if (rc != MZ_BUF_ERROR) return std::nullopt;
        if (cap >= 32 * 1024 * 1024) return std::nullopt;
        cap *= 2;
    }
    return std::nullopt;
}

void appendNum(std::string& out, double v) {
    char buf[32];
    const double rounded = std::round(v * 100.0) / 100.0;
    std::snprintf(buf, sizeof buf, "%.2f", rounded);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    out += s;
}

std::string buildPageStream(const ScribblePage& page, int pageNum1Based) {
    const ScribblePageDims dims = scribblePageDims(page.size);
    const double pageW = dims.widthPt;
    const double pageH = dims.heightPt;
    const double drawTop = dims.drawHeightPt();  // PDF y-axis points up

    std::string s;
    s.reserve(4096);

    // Subtle page header ("Scribbles - p. N") + hairline divider.
    s += "q 0.55 g BT /F1 8 Tf 16 ";
    appendNum(s, pageH - (dims.headerPt * 0.64));
    s += " Td (Scribbles - p. " + std::to_string(pageNum1Based) + ") Tj ET ";
    s += "0.85 G 0.5 w 0 ";
    appendNum(s, drawTop);
    s += " m ";
    appendNum(s, pageW);
    s += " ";
    appendNum(s, drawTop);
    s += " l S Q\n";

    // Optional light dot-grid or ruled background matching screen coordinates.
    if (page.grid == ScribbleGrid::Dots) {
        // Round-cap zero-length dashes draw each row of dots in a single segment (15x smaller & faster PDFs).
        s += "q 0.80 G 1.1 w 1 J [0 ";
        appendNum(s, dims.dotStepPt);
        s += "] 0 d\n";
        const double step = dims.dotStepPt;
        const double xEnd = pageW - 14.0;
        for (double y = drawTop - step; y >= 14.0; y -= step) {
            appendNum(s, step);
            s += " ";
            appendNum(s, y);
            s += " m ";
            appendNum(s, xEnd);
            s += " ";
            appendNum(s, y);
            s += " l\n";
        }
        s += "S Q\n";
    } else if (page.grid == ScribbleGrid::Ruled) {
        s += "q 0.86 G 0.45 w\n";
        const double step = dims.ruleStepPt;
        for (double y = drawTop - step; y >= 16.0; y -= step) {
            s += "16 ";
            appendNum(s, y);
            s += " m ";
            appendNum(s, pageW - 16.0);
            s += " ";
            appendNum(s, y);
            s += " l\n";
        }
        s += "S Q\n";
    }

    auto emitStroke = [&](const ScribbleStroke& st) {
        if (st.pts.empty()) return;
        double r = 0, g = 0, b = 0;
        parseHexRgb(st.color, r, g, b);
        const double wPt = std::clamp(static_cast<double>(st.width) * (pageW / 1000.0), 0.4, 36.0);
        s += "q ";
        if (st.tool == ScribbleTool::Highlighter) s += "/GS1 gs 0 J 1 j ";
        else s += "1 J 1 j ";
        char cbuf[64];
        std::snprintf(cbuf, sizeof cbuf, "%.3f %.3f %.3f RG ", r, g, b);
        s += cbuf;
        appendNum(s, wPt);
        s += " w\n";

        std::vector<ScribbleVec2> pts;
        pts.reserve(st.pts.size());
        for (const auto& pt : st.pts) {
            const double x = std::clamp(static_cast<double>(pt.x), 0.0, 1.0) * pageW;
            const double y = (1.0 - std::clamp(static_cast<double>(pt.y), 0.0, 1.0)) * drawTop;
            pts.push_back({x, y});
        }

        appendNum(s, pts[0].x);
        s += " ";
        appendNum(s, pts[0].y);
        s += " m\n";
        if (pts.size() == 1) {
            appendNum(s, pts[0].x + 0.1);
            s += " ";
            appendNum(s, pts[0].y);
            s += " l\n";
        } else {
            const auto segs = buildSmoothStrokePath(pts);
            for (const auto& seg : segs) {
                if (seg.line) {
                    appendNum(s, seg.end.x);
                    s += " ";
                    appendNum(s, seg.end.y);
                    s += " l\n";
                } else {
                    appendNum(s, seg.c1.x);
                    s += " ";
                    appendNum(s, seg.c1.y);
                    s += " ";
                    appendNum(s, seg.c2.x);
                    s += " ";
                    appendNum(s, seg.c2.y);
                    s += " ";
                    appendNum(s, seg.end.x);
                    s += " ";
                    appendNum(s, seg.end.y);
                    s += " c\n";
                }
            }
        }
        s += "S Q\n";
    };

    // Draw highlighter strokes first so pen/marker ink always remains crisp on top.
    for (const auto& st : page.strokes)
        if (st.tool == ScribbleTool::Highlighter) emitStroke(st);
    for (const auto& st : page.strokes)
        if (st.tool != ScribbleTool::Highlighter) emitStroke(st);

    return s;
}

}  // namespace

ScribblePageDims scribblePageDims(ScribblePageSize size) {
    switch (size) {
        case ScribblePageSize::A4: return {595.28, 841.89, 22.0, 18.0, 24.0};
        case ScribblePageSize::Letter: return {612.0, 792.0, 22.0, 18.0, 24.0};
        case ScribblePageSize::A5: return {419.53, 595.28, 18.0, 14.0, 18.0};
        case ScribblePageSize::HalfLetter: return {612.0, 396.0, 22.0, 18.0, 24.0};
    }
    return {595.28, 841.89, 22.0, 18.0, 24.0};
}

const char* scribblePageSizeLabel(ScribblePageSize size) {
    switch (size) {
        case ScribblePageSize::A4: return "A4";
        case ScribblePageSize::Letter: return "Letter";
        case ScribblePageSize::A5: return "A5";
        case ScribblePageSize::HalfLetter: return "Wide";
    }
    return "A4";
}

ScribblePageSize scribblePageSizeFromInt(int v) {
    switch (v) {
        case 1: return ScribblePageSize::Letter;
        case 2: return ScribblePageSize::A5;
        case 3: return ScribblePageSize::HalfLetter;
        default: return ScribblePageSize::A4;
    }
}

int scribbleLastModifiedPageIndex(const ScribbleDoc& doc) {
    if (doc.pages.empty()) return 0;
    int bestIdx = -1;
    int64_t bestMs = 0;
    for (size_t i = 0; i < doc.pages.size(); ++i) {
        if (doc.pages[i].modifiedMs > bestMs) {
            bestMs = doc.pages[i].modifiedMs;
            bestIdx = static_cast<int>(i);
        }
    }
    if (bestIdx >= 0) return bestIdx;
    // Legacy documents without timestamps: open the last non-empty page (or page 0 if all empty).
    for (int i = static_cast<int>(doc.pages.size()) - 1; i >= 0; --i) {
        if (!doc.pages[static_cast<size_t>(i)].strokes.empty()) return i;
    }
    return 0;
}

std::vector<ScribbleVec2> smoothStrokePoints(const std::vector<ScribbleVec2>& raw, double dpTolerancePx) {
    if (raw.size() <= 2) return raw;
    // Step 1: drop consecutive duplicate/near-duplicate points (< 0.5 px) so stylus jitter clusters don't kink curves.
    std::vector<ScribbleVec2> dedup;
    dedup.reserve(raw.size());
    dedup.push_back(raw.front());
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
        const double dx = raw[i].x - dedup.back().x;
        const double dy = raw[i].y - dedup.back().y;
        if (dx * dx + dy * dy >= 0.25) dedup.push_back(raw[i]);
    }
    if (std::hypot(raw.back().x - dedup.back().x, raw.back().y - dedup.back().y) > 1e-4 || dedup.size() == 1) {
        dedup.push_back(raw.back());
    }
    if (dedup.size() <= 2) return dedup;

    // Step 2: 1-pass corner-preserving [0.25, 0.5, 0.25] smoothing (keeps endpoints & sharp cusps crisp).
    std::vector<ScribbleVec2> sm = dedup;
    for (size_t i = 1; i + 1 < dedup.size(); ++i) {
        if (turnCosine(dedup[i - 1], dedup[i], dedup[i + 1]) < 0.2) continue;  // preserve sharp corners (v, z, 7, M)
        sm[i].x = 0.25 * dedup[i - 1].x + 0.5 * dedup[i].x + 0.25 * dedup[i + 1].x;
        sm[i].y = 0.25 * dedup[i - 1].y + 0.5 * dedup[i].y + 0.25 * dedup[i + 1].y;
    }

    // Step 3: gentle Douglas-Peucker simplification to stay compact while preserving curved fidelity.
    if (dpTolerancePx <= 0.0 || sm.size() <= 2) return sm;
    std::vector<bool> keep(sm.size(), false);
    keep.front() = keep.back() = true;
    dpSimplifyVec(sm, 0, sm.size() - 1, dpTolerancePx * dpTolerancePx, keep);
    std::vector<ScribbleVec2> out;
    out.reserve(sm.size());
    for (size_t i = 0; i < sm.size(); ++i)
        if (keep[i]) out.push_back(sm[i]);
    return out;
}

std::vector<ScribbleCubic> buildSmoothStrokePath(const std::vector<ScribbleVec2>& pts) {
    std::vector<ScribbleCubic> out;
    if (pts.size() < 2) return out;
    if (pts.size() == 2) {
        out.push_back({pts[0], pts[1], pts[1], true});
        return out;
    }
    out.reserve(pts.size());
    ScribbleVec2 cur = pts[0];
    for (size_t i = 1; i + 1 < pts.size(); ++i) {
        const ScribbleVec2 q = pts[i];
        const ScribbleVec2 next = pts[i + 1];
        // Preserve genuine sharp cusps (> ~99° turn) as crisp vertices.
        if (turnCosine(pts[i - 1], q, next) < -0.15) {
            out.push_back({cur, q, q, true});
            cur = q;
            continue;
        }
        const ScribbleVec2 mid{(q.x + next.x) * 0.5, (q.y + next.y) * 0.5};
        // Exact degree elevation of quadratic Bézier (cur, q, mid) to cubic Bézier (cur, c1, c2, mid).
        const ScribbleVec2 c1{cur.x + (2.0 / 3.0) * (q.x - cur.x), cur.y + (2.0 / 3.0) * (q.y - cur.y)};
        const ScribbleVec2 c2{mid.x + (2.0 / 3.0) * (q.x - mid.x), mid.y + (2.0 / 3.0) * (q.y - mid.y)};
        out.push_back({c1, c2, mid, false});
        cur = mid;
    }
    out.push_back({cur, pts.back(), pts.back(), true});
    return out;
}

namespace {
void appendJsonStr(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out.append(buf);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
}

void appendJsonFixed(std::string& out, double v, int decimals) {
    char buf[32];
    int n = std::snprintf(buf, sizeof buf, decimals == 2 ? "%.2f" : "%.4f", v);
    if (n <= 0) {
        out.push_back('0');
        return;
    }
    // Trim trailing zeros after decimal point for compact JSON (matches nlohmann::json output).
    while (n > 1 && buf[n - 1] == '0') --n;
    if (n > 1 && buf[n - 1] == '.') --n;
    if (n == 2 && buf[0] == '-' && buf[1] == '0') {
        out.push_back('0');
        return;
    }
    out.append(buf, static_cast<size_t>(n));
}
}  // namespace

std::string serializeScribbleDoc(const ScribbleDoc& doc) {
    size_t estPts = 0;
    for (const auto& p : doc.pages)
        for (const auto& st : p.strokes) estPts += st.pts.size();
    std::string out;
    out.reserve(256 + doc.pages.size() * 96 + estPts * 16);
    out += "{\"v\":";
    out += std::to_string(doc.version);
    out += ",\"pages\":[";
    for (size_t pi = 0; pi < doc.pages.size(); ++pi) {
        if (pi) out.push_back(',');
        const auto& p = doc.pages[pi];
        out += "{\"id\":";
        appendJsonStr(out, p.id);
        out += ",\"grid\":\"";
        out += gridName(p.grid);
        out += "\",\"size\":\"";
        out += sizeName(p.size);
        out.push_back('"');
        if (p.modifiedMs > 0) {
            out += ",\"m\":";
            out += std::to_string(p.modifiedMs);
        }
        out += ",\"strokes\":[";
        for (size_t si = 0; si < p.strokes.size(); ++si) {
            if (si) out.push_back(',');
            const auto& st = p.strokes[si];
            out += "{\"t\":\"";
            out += toolName(st.tool);
            out += "\",\"c\":";
            appendJsonStr(out, st.color);
            out += ",\"w\":";
            appendJsonFixed(out, st.width, 2);
            out += ",\"p\":[";
            for (size_t ki = 0; ki < st.pts.size(); ++ki) {
                if (ki) out.push_back(',');
                appendJsonFixed(out, st.pts[ki].x, 4);
                out.push_back(',');
                appendJsonFixed(out, st.pts[ki].y, 4);
            }
            out += "]}";
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

std::optional<ScribbleDoc> parseScribbleDoc(const std::string& raw) {
    if (raw.empty()) return std::nullopt;
    const json j = json::parse(raw, nullptr, false);
    if (!j.is_object() || !j.contains("pages") || !j["pages"].is_array()) return std::nullopt;
    ScribbleDoc doc;
    doc.version = j.value("v", 1);
    int seq = 0;
    for (const auto& pj : j["pages"]) {
        if (!pj.is_object()) continue;
        ScribblePage page;
        page.id = pj.value("id", "sc-" + std::to_string(++seq));
        page.grid = parseGrid(pj.value("grid", "dots"));
        // Legacy v1 pages had no "size" key and used landscape Half-Letter (612 x 396 pt).
        page.size = pj.contains("size") && pj["size"].is_string() ? parseSize(pj["size"].get<std::string>())
                                                                   : ScribblePageSize::HalfLetter;
        page.modifiedMs = pj.value("m", int64_t{0});
        if (pj.contains("strokes") && pj["strokes"].is_array()) {
            for (const auto& sj : pj["strokes"]) {
                if (!sj.is_object() || !sj.contains("p") || !sj["p"].is_array()) continue;
                ScribbleStroke st;
                st.tool = parseTool(sj.value("t", "pen"));
                st.color = sj.value("c", "#000000");
                st.width = sj.value("w", 2.0f);
                const auto& pts = sj["p"];
                st.pts.reserve(pts.size() / 2);
                for (size_t i = 0; i + 1 < pts.size(); i += 2) {
                    if (pts[i].is_number() && pts[i + 1].is_number())
                        st.pts.push_back({pts[i].get<float>(), pts[i + 1].get<float>()});
                }
                if (!st.pts.empty()) page.strokes.push_back(std::move(st));
            }
        }
        doc.pages.push_back(std::move(page));
    }
    return doc;
}

std::string encodeScribblePdf(const ScribbleDoc& docIn) {
    ScribbleDoc doc = docIn;
    if (doc.pages.empty()) doc.pages.push_back({"sc-1", ScribbleGrid::Dots, {}, ScribblePageSize::A4, 0});

    // Object numbering:
    //   1 = Catalog
    //   2 = Pages
    //   3 = Font (/Helvetica)
    //   4 = ExtGState (/GS1, translucent Multiply for highlighter)
    //   5 = Embedded lossless ZkScribbles JSON stream
    //   For each page i (0..N-1):
    //     6 + 2*i     = Page object
    //     6 + 2*i + 1 = Page content stream
    const size_t nPages = doc.pages.size();
    const size_t totalObjs = 5 + 2 * nPages;

    std::string pdf = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    std::vector<size_t> offsets(totalObjs + 1, 0);

    auto startObj = [&](size_t id) {
        offsets[id] = pdf.size();
        pdf += std::to_string(id) + " 0 obj\n";
    };
    auto endObj = [&]() { pdf += "endobj\n"; };

    // 1: Catalog (references custom /ZKScribbles 5 0 R so it survives standard PDF readers intact)
    startObj(1);
    pdf += "<< /Type /Catalog /Pages 2 0 R /ZKScribbles 5 0 R >>\n";
    endObj();

    // 2: Pages
    startObj(2);
    pdf += "<< /Type /Pages /Kids [";
    for (size_t i = 0; i < nPages; ++i) {
        if (i) pdf += " ";
        pdf += std::to_string(6 + 2 * i) + " 0 R";
    }
    pdf += "] /Count " + std::to_string(nPages) + " >>\n";
    endObj();

    // 3: Built-in Helvetica (zero embedded font bytes)
    startObj(3);
    pdf += "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\n";
    endObj();

    // 4: ExtGState for translucent Multiply highlighter
    startObj(4);
    pdf += "<< /Type /ExtGState /ca 0.34 /CA 0.34 /BM /Multiply >>\n";
    endObj();

    // 5: Embedded lossless JSON payload (Flate-compressed)
    const std::string rawJson = serializeScribbleDoc(doc);
    const std::string compJson = flateCompress(rawJson);
    const bool jsonCompressed = !compJson.empty();
    const std::string& jsonStream = jsonCompressed ? compJson : rawJson;
    startObj(5);
    pdf += "<< /Type /ZKScribbles /Version 1 ";
    if (jsonCompressed) pdf += "/Filter /FlateDecode ";
    pdf += "/Length " + std::to_string(jsonStream.size()) + " >>\nstream\n";
    pdf.append(jsonStream);
    pdf += "\nendstream\n";
    endObj();

    // Page & content stream objects
    for (size_t i = 0; i < nPages; ++i) {
        const size_t pageObj = 6 + 2 * i;
        const size_t contentObj = 6 + 2 * i + 1;
        const std::string rawStream = buildPageStream(doc.pages[i], static_cast<int>(i + 1));
        const std::string compStream = flateCompress(rawStream);
        const bool compressed = !compStream.empty();
        const std::string& body = compressed ? compStream : rawStream;

        const ScribblePageDims dims = scribblePageDims(doc.pages[i].size);
        startObj(pageObj);
        pdf += "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ";
        appendNum(pdf, dims.widthPt);
        pdf += " ";
        appendNum(pdf, dims.heightPt);
        pdf += "] /Resources << /Font << /F1 3 0 R >> /ExtGState << /GS1 4 0 R >> >> /Contents " +
               std::to_string(contentObj) + " 0 R >>\n";
        endObj();

        startObj(contentObj);
        pdf += "<< ";
        if (compressed) pdf += "/Filter /FlateDecode ";
        pdf += "/Length " + std::to_string(body.size()) + " >>\nstream\n";
        pdf.append(body);
        pdf += "\nendstream\n";
        endObj();
    }

    // Cross-reference table
    const size_t xrefPos = pdf.size();
    pdf += "xref\n0 " + std::to_string(totalObjs + 1) + "\n";
    pdf += "0000000000 65535 f \n";
    for (size_t i = 1; i <= totalObjs; ++i) {
        char line[32];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", offsets[i]);
        pdf += line;
    }
    pdf += "trailer\n<< /Size " + std::to_string(totalObjs + 1) + " /Root 1 0 R >>\n";
    pdf += "startxref\n" + std::to_string(xrefPos) + "\n%%EOF\n";
    return pdf;
}

std::optional<ScribbleDoc> decodeScribblePdf(const std::string& pdf) {
    const size_t marker = pdf.find("/Type /ZKScribbles");
    if (marker == std::string::npos) return std::nullopt;
    const size_t dictEnd = pdf.find(">>", marker);
    if (dictEnd == std::string::npos) return std::nullopt;
    const std::string dict = pdf.substr(marker, dictEnd - marker);

    const bool flate = dict.find("/FlateDecode") != std::string::npos;
    const size_t lenPos = dict.find("/Length ");
    if (lenPos == std::string::npos) return std::nullopt;
    size_t len = 0;
    if (std::sscanf(dict.c_str() + lenPos + 8, "%zu", &len) != 1) return std::nullopt;

    const size_t streamKw = pdf.find("stream", dictEnd);
    if (streamKw == std::string::npos) return std::nullopt;
    size_t dataStart = streamKw + 6;
    if (dataStart < pdf.size() && pdf[dataStart] == '\r') ++dataStart;
    if (dataStart < pdf.size() && pdf[dataStart] == '\n') ++dataStart;
    if (dataStart + len > pdf.size()) return std::nullopt;

    if (flate) {
        auto raw = flateDecompress(reinterpret_cast<const unsigned char*>(pdf.data() + dataStart), len);
        if (!raw) return std::nullopt;
        return parseScribbleDoc(*raw);
    }
    return parseScribbleDoc(pdf.substr(dataStart, len));
}

std::string scribblePinComment(const std::string& scribblesAttKey, int page1Based, const std::string& label) {
    const int p = std::max(1, page1Based);
    std::string out;
    if (!label.empty()) out += label + "\n";
    out += "Scribble p. " + std::to_string(p) + "\nzotero://open-pdf/library/items/" + scribblesAttKey +
           "?page=" + std::to_string(p);
    return out;
}

std::optional<ScribbleRef> parseScribblePinComment(const std::string& comment) {
    static const std::regex re(R"(zotero://open-pdf/library/items/([A-Z0-9]{8})\?page=([1-9]\d*))");
    std::smatch m;
    if (!std::regex_search(comment, m, re)) return std::nullopt;
    int page = 0;
    try {
        page = std::stoi(m[2].str());
    } catch (...) {
        return std::nullopt;
    }
    if (page <= 0) return std::nullopt;
    return ScribbleRef{m[1].str(), page};
}

std::string updateScribblePinComment(const std::string& comment, int newPage1Based) {
    const auto ref = parseScribblePinComment(comment);
    if (!ref) return comment;
    const int p = std::max(1, newPage1Based);
    std::string out = comment;
    // Replace the URI page parameter.
    const std::string oldUri = "zotero://open-pdf/library/items/" + ref->attachmentKey + "?page=" + std::to_string(ref->page);
    const std::string newUri = "zotero://open-pdf/library/items/" + ref->attachmentKey + "?page=" + std::to_string(p);
    if (const size_t pos = out.find(oldUri); pos != std::string::npos) out.replace(pos, oldUri.size(), newUri);
    // Replace matching "Scribble p. <old>" label if present.
    const std::string oldLbl = "Scribble p. " + std::to_string(ref->page);
    const std::string newLbl = "Scribble p. " + std::to_string(p);
    if (const size_t pos = out.find(oldLbl); pos != std::string::npos) out.replace(pos, oldLbl.size(), newLbl);
    return out;
}

}  // namespace zk
