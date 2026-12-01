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

// Landscape half-letter (8.5" x 5.5" = 612 x 396 pt): matches the 1/3–2/3 drawer nicely and
// reads cleanly in Zotero desktop / iOS split view.
constexpr double kPageW = 612.0;
constexpr double kPageH = 396.0;
constexpr double kHeaderH = 22.0;
constexpr double kDrawTop = kPageH - kHeaderH;  // PDF y-axis points up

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
    const double rounded = std::round(v * 10.0) / 10.0;
    if (std::abs(rounded - std::round(rounded)) < 0.01) {
        std::snprintf(buf, sizeof buf, "%.0f", rounded);
    } else {
        std::snprintf(buf, sizeof buf, "%.1f", rounded);
    }
    out += buf;
}

std::string buildPageStream(const ScribblePage& page, int pageNum1Based) {
    std::string s;
    s.reserve(4096);

    // Subtle page header ("Scribbles · p. N") + hairline divider.
    s += "q 0.55 g BT /F1 8 Tf 16 ";
    appendNum(s, kPageH - 14.0);
    s += " Td (Scribbles - p. " + std::to_string(pageNum1Based) + ") Tj ET ";
    s += "0.85 G 0.5 w 0 ";
    appendNum(s, kDrawTop);
    s += " m ";
    appendNum(s, kPageW);
    s += " ";
    appendNum(s, kDrawTop);
    s += " l S Q\n";

    // Optional light dot-grid or ruled background.
    if (page.grid == ScribbleGrid::Dots) {
        s += "q 0.80 G 1.1 w 1 J\n";
        for (double y = kDrawTop - 18.0; y >= 14.0; y -= 18.0) {
            for (double x = 18.0; x <= kPageW - 14.0; x += 18.0) {
                appendNum(s, x);
                s += " ";
                appendNum(s, y);
                s += " m ";
                appendNum(s, x);
                s += " ";
                appendNum(s, y);
                s += " l S\n";
            }
        }
        s += "Q\n";
    } else if (page.grid == ScribbleGrid::Ruled) {
        s += "q 0.86 G 0.45 w\n";
        for (double y = kDrawTop - 24.0; y >= 16.0; y -= 24.0) {
            s += "16 ";
            appendNum(s, y);
            s += " m ";
            appendNum(s, kPageW - 16.0);
            s += " ";
            appendNum(s, y);
            s += " l S\n";
        }
        s += "Q\n";
    }

    auto emitStroke = [&](const ScribbleStroke& st) {
        if (st.pts.empty()) return;
        double r = 0, g = 0, b = 0;
        parseHexRgb(st.color, r, g, b);
        const double wPt = std::clamp(static_cast<double>(st.width) * (kPageW / 1000.0), 0.4, 36.0);
        s += "q ";
        if (st.tool == ScribbleTool::Highlighter) s += "/GS1 gs 0 J 1 j ";
        else s += "1 J 1 j ";
        char cbuf[64];
        std::snprintf(cbuf, sizeof cbuf, "%.3f %.3f %.3f RG ", r, g, b);
        s += cbuf;
        appendNum(s, wPt);
        s += " w\n";

        auto px = [](float nx) { return std::clamp(static_cast<double>(nx), 0.0, 1.0) * kPageW; };
        auto py = [](float ny) { return (1.0 - std::clamp(static_cast<double>(ny), 0.0, 1.0)) * kDrawTop; };

        appendNum(s, px(st.pts[0].x));
        s += " ";
        appendNum(s, py(st.pts[0].y));
        s += " m\n";
        if (st.pts.size() == 1) {
            appendNum(s, px(st.pts[0].x) + 0.1);
            s += " ";
            appendNum(s, py(st.pts[0].y));
            s += " l\n";
        } else {
            for (size_t i = 1; i < st.pts.size(); ++i) {
                appendNum(s, px(st.pts[i].x));
                s += " ";
                appendNum(s, py(st.pts[i].y));
                s += " l\n";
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

std::string serializeScribbleDoc(const ScribbleDoc& doc) {
    json j;
    j["v"] = doc.version;
    json pages = json::array();
    for (const auto& p : doc.pages) {
        json pj;
        pj["id"] = p.id;
        pj["grid"] = gridName(p.grid);
        json strokes = json::array();
        for (const auto& st : p.strokes) {
            json sj;
            sj["t"] = toolName(st.tool);
            sj["c"] = st.color;
            sj["w"] = std::round(st.width * 100.0) / 100.0;
            json pts = json::array();
            for (const auto& pt : st.pts) {
                pts.push_back(std::round(pt.x * 10000.0) / 10000.0);
                pts.push_back(std::round(pt.y * 10000.0) / 10000.0);
            }
            sj["p"] = std::move(pts);
            strokes.push_back(std::move(sj));
        }
        pj["strokes"] = std::move(strokes);
        pages.push_back(std::move(pj));
    }
    j["pages"] = std::move(pages);
    return j.dump();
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
    if (doc.pages.empty()) doc.pages.push_back({"sc-1", ScribbleGrid::Dots, {}});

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

        startObj(pageObj);
        pdf += "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ";
        appendNum(pdf, kPageW);
        pdf += " ";
        appendNum(pdf, kPageH);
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
