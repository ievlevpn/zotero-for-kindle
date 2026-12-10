#include "ui/widgets.h"

#include "ui/item_icons.h"
#include "ui/metrics.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>

#include <glib.h>

#include <nlohmann/json.hpp>

#include "core/stroke_smooth.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"

namespace zk {

using namespace theme;

namespace {

const TextStyle kChipStyle{kSans, 7, 500};
constexpr int kChipPad = 34, kChipGap = 18;

std::string thousandsOf(int64_t n) {
    std::string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), ",");
    return s;
}

std::string metaOf(const ItemRow& r) {
    if (r.progress < 0) return "new";
    if (r.progress <= 0) return "opened";
    return std::to_string(static_cast<int>(r.progress * 100 + 0.5)) + "%";
}

std::string filesOf(const ItemRow& r) { return r.files > 1 ? std::to_string(r.files) + " files" : ""; }

std::string authorsOf(const std::string& byline) {
    const size_t dot = byline.find(" · ");
    return dot == std::string::npos ? byline : byline.substr(0, dot);
}

std::string openedAgo(int64_t openedMs, int64_t nowMs) {
    const int64_t days = (nowMs - openedMs) / (24 * 3600 * 1000LL);
    if (days < 1) return "opened today";
    if (days < 2) return "opened yesterday";
    if (days < 7) return "opened " + std::to_string(days) + " days ago";
    std::time_t t = static_cast<std::time_t>(openedMs / 1000);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "opened %Y-%m-%d", &tm);
    return buf;
}

}  // namespace

std::string cardMetaText(const ItemRow& row, int highlights, int64_t openedMs, int64_t nowMs) {
    std::string meta = std::to_string(highlights) + (highlights == 1 ? " highlight" : " highlights");
    if (openedMs > 0) {
        if (row.progress > 0) meta = std::to_string(static_cast<int>(row.progress * 100 + 0.5)) + "% · " + meta;
        return meta + " · " + openedAgo(openedMs, nowMs);
    }
    return highlights ? meta + " · new" : "new";
}

std::string itemCardMeta(Library& lib, const ItemRow& row, int64_t nowMs) {
    const size_t highlights = row.attachmentKey.empty() ? 0 : lib.annotationsFor(row.attachmentKey).size();
    int64_t opened = 0;
    if (auto st = lib.readingState(row.key)) opened = st->openedMs;
    return cardMetaText(row, static_cast<int>(highlights), opened, nowMs);
}

std::string itemTypeLabel(const std::string& itemType) {
    if (itemType.empty() || itemType == "attachment") return "File";
    std::string s;
    for (char c : itemType) {
        if (std::isupper(static_cast<unsigned char>(c))) {
            s += ' ';
            s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            s += c;
        }
    }
    s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

bool isBookRow(const ItemRow& r) { return r.itemType == "book" || r.itemType == "bookSection" || r.badge == "EPUB"; }

CoverLook coverLook(const ItemRow& r) {
    if (!isBookRow(r)) return CoverLook::Paper;
    uint32_t h = 2166136261u;  // FNV-1a: the same look for a key on every Kindle and every run
    for (unsigned char c : r.key) {
        h ^= c;
        h *= 16777619u;
    }
    static constexpr CoverLook kLooks[] = {CoverLook::Ink, CoverLook::Grey, CoverLook::Framed};
    return kLooks[h % 3];
}

CoverTitle coverTitle(const ItemRow& item, int w) {
    // Home's card is 290 wide; a narrower cover (a shelf's tile) has narrower margins and sets its
    // title smaller in proportion (7 pt at least), and smaller still (to 6 pt) until its longest word
    // fits unbroken; a word that still doesn't is cut with "…". A paper sets its title at 0.8 of a
    // book's (6 pt at least); a framed book keeps its text inside the inner frame.
    const std::string title = item.title.empty() ? "Untitled" : item.title;
    const CoverLook look = coverLook(item);
    CoverTitle t;
    t.pad = w < 230 ? 16 : w < 290 ? 20 : 26;
    if (w < 290) t.pt = std::max(7.0, std::round(9.0 * w / 290 * 2) / 2);
    if (look == CoverLook::Paper) t.pt = std::max(6.0, std::round(t.pt * 0.8 * 2) / 2);
    if (look == CoverLook::Framed) t.pad = static_cast<int>(std::lround(w * 0.05 + t.pad * 0.6));
    std::vector<std::string> words;
    for (size_t at = 0; at < title.size();) {
        const size_t end = std::min(title.find(' ', at), title.size());
        if (end > at) words.push_back(title.substr(at, end - at));
        at = end + 1;
    }
    // Drawn at paint time on every redraw, so measured sparingly: each word once at the starting size,
    // the size chosen by scaling those widths (text widens in proportion to its size) and checked
    // where a word comes near the room, and a cut found by halving rather than a character at a time.
    const int room = w - 2 * t.pad;
    const auto wide = [&](const std::string& word) { return measureText(word, {kSerif, t.pt, 700}, 10000, 1).width; };
    const double pt0 = t.pt;
    std::vector<int> at0;
    for (const auto& word : words) at0.push_back(wide(word));
    std::vector<int> now = at0;  // the words' widths at t.pt: measured, or scaled where far from the room
    const auto sizeTo = [&](double pt) {
        t.pt = pt;
        for (size_t i = 0; i < words.size(); ++i) {
            const double scaled = at0[i] * pt / pt0;
            now[i] = pt == pt0 ? at0[i] : scaled < room * 0.9 ? static_cast<int>(scaled) : wide(words[i]);
        }
    };
    const auto fits = [&] { return std::all_of(now.begin(), now.end(), [&](int x) { return x <= room; }); };
    if (!fits()) {
        const int widest = *std::max_element(at0.begin(), at0.end());
        sizeTo(std::max(6.0, std::min(pt0, std::floor(pt0 * room / widest * 2) / 2)));
        while (t.pt > 6 && !fits()) sizeTo(t.pt - 0.5);
    }
    for (size_t i = 0; i < words.size(); ++i) {
        if (now[i] <= room) continue;
        // The longest start of the word that fits with "…": the character ends, then a binary search.
        const std::string& word = words[i];
        std::vector<size_t> ends{0};
        for (const char* c = word.c_str(); *c; c = g_utf8_next_char(c)) ends.push_back(g_utf8_next_char(c) - word.c_str());
        size_t lo = 0, hi = ends.size() - 2;  // ends[lo] fits (the empty start always counts), the whole word doesn't
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            if (wide(word.substr(0, ends[mid]) + "…") <= room) lo = mid;
            else hi = mid - 1;
        }
        words[i] = word.substr(0, ends[lo]) + "…";
    }
    for (size_t i = 0; i < words.size(); ++i) t.text += (i ? " " : "") + words[i];
    return t;
}

void drawCover(cairo_t* cr, Rect r, const ItemRow& item) {
    const CoverLook look = coverLook(item);
    const CoverTitle ct = coverTitle(item, r.w);
    const std::string& title = ct.text;
    const double titlePt = ct.pt;
    const int pad = ct.pad;
    const std::string authors = authorsOf(item.byline);
    switch (look) {
        case CoverLook::Ink: bookCover(cr, r, title, authors, 28, 255, 187, 164, false, titlePt, pad); break;
        case CoverLook::Grey: bookCover(cr, r, title, authors, 214, kInk, 51, 86, false, titlePt, pad); break;
        case CoverLook::Framed: bookCover(cr, r, title, authors, 255, kInk, kInk, 102, true, titlePt, pad); break;
        case CoverLook::Paper: {
            std::string venue = item.publication;
            if (venue.empty() && !item.itemType.empty() && item.itemType != "attachment") venue = itemTypeLabel(item.itemType);
            if (!venue.empty()) {
                gchar* up = g_utf8_strup(venue.c_str(), -1);
                venue = up;
                g_free(up);
            }
            paperCover(cr, r, venue, item.year > 0 ? std::to_string(item.year) : "", title, authors, titlePt, pad);
            break;
        }
    }
}

std::string shelfMeta(const ItemRow& item) {
    if (item.read) return "Read";
    if (item.progress < 0) return "New";
    return std::to_string(static_cast<int>(item.progress * 100 + 0.5)) + "%";
}

void drawItemTile(cairo_t* cr, Rect r, const ItemRow& item, const std::string& status) {
    fillRect(cr, r, 255);
    const Rect cover{r.x, r.y, r.w, r.w * 3 / 2};
    drawCover(cr, cover, item);
    const int barY = cover.y + cover.h + 18;
    if (item.progress >= 0) progressBar(cr, {r.x, barY, r.w, 8}, item.progress);
    const int lineY = barY + 8 + 12;
    if (status.empty()) drawText(cr, shelfMeta(item), {kSans, 7, 400, false, kSecondary}, {r.x, lineY, r.w, r.y + r.h - lineY}, 1);
    else drawText(cr, status, {kSans, 7, 500, false, kInk}, {r.x, lineY, r.w, r.y + r.h - lineY}, 1);
}

void drawItemCard(cairo_t* cr, Rect r, const ItemRow& item, const std::string& label, const std::string& meta,
                  const std::string& status) {
    const std::string title = item.title.empty() ? "Untitled" : item.title;
    const Rect cover{r.x, r.y, 290, r.h};
    drawCover(cr, cover, item);
    const int colX = cover.x + cover.w + 48, colW = r.x + r.w - colX;
    int top = r.y + 6;
    if (!label.empty()) {
        drawText(cr, label, {kSans, 7, 700, false, kSecondary}, {colX, top, colW, 50}, 1);
        top = r.y + 58;
    }
    const Rect bar{colX, r.y + r.h - 92, colW, 10};
    const TextStyle bylineStyle{kSans, 8, 400, false, kSecondary};
    const int bylineH = measureText(item.byline.empty() ? " " : item.byline, bylineStyle, colW, 1).height;
    const int bylineY = bar.y - 24 - bylineH;
    drawText(cr, title, {kSerif, 13, 700}, {colX, top, colW, bylineY - 16 - top}, 3);
    drawText(cr, item.byline, bylineStyle, {colX, bylineY, colW, bylineH + 4}, 1);
    progressBar(cr, bar, item.progress > 0 ? item.progress : 0);
    if (status.empty()) drawText(cr, meta, {kSans, 7, 400, false, kSecondary}, {colX, r.y + r.h - 64, colW, 70}, 2);
    else drawText(cr, status, {kSans, 7, 500, false, kInk}, {colX, r.y + r.h - 64, colW, 70}, 2);
}

std::string itemRowMeta(const ItemRow& item) {
    const std::string files = filesOf(item);
    if (item.read) return files;
    return files.empty() ? metaOf(item) : files + " · " + metaOf(item);
}

void drawItemRow(cairo_t* cr, Rect row, const ItemRow& item, const std::string& status) {
    fillRect(cr, row, 255);
    const int badgeW = 74;
    itemTypeIcon(cr, {row.x, row.y + 26, badgeW, 92}, item.itemType, item.badge);
    const int tx = row.x + badgeW + 38, tw = row.x + row.w - tx;
    const TextStyle metaStyle{kSans, 6.5, 400, false, kTertiary};
    // "2 files · 45%": the meta column widens for the count.
    const std::string files = filesOf(item), meta = itemRowMeta(item);
    const int readW = item.read ? measureText("Read", {kSans, 6.5, 700, false, kInk}, tw, 1).width + 50 : 0;
    const int metaW = std::max(150, (meta.empty() ? 0 : measureText(meta + (item.read ? " ·" : ""), metaStyle, tw, 1).width + 10) + readW);
    const int bottom = row.y + row.h - 12;
    const TextStyle titleStyle{kSerif, 10, 700};
    const TextStyle bylineStyle{kSans, 7.5, 400, false, kSecondary};
    const TextStyle statusStyle{kSans, 7, 500, false, kInk};
    const std::string title = item.title.empty() ? "Untitled" : item.title;
    const std::string line2 = status.empty() ? item.byline : status;
    const TextStyle& line2Style = status.empty() ? bylineStyle : statusStyle;
    const int line2W = status.empty() ? tw - metaW - 12 : tw;
    const int line2H = measureText(line2.empty() ? " " : line2, line2Style, line2W, status.empty() ? 1 : 2).height;
    const int titleY = row.y + 16;
    TextResult tr = drawText(cr, title, titleStyle, {tx, titleY, tw, bottom - line2H - 6 - titleY}, 2);
    const int y2 = titleY + tr.height + 6;
    drawText(cr, line2, line2Style, {tx, y2, line2W, bottom - y2}, status.empty() ? 1 : 2);
    if (status.empty() && item.read) {  // "✓ Read" instead of the progress, the tick drawn (fonts may lack ✓)
        const TextStyle readStyle{kSans, 6.5, 700, false, kInk};
        const int textW = measureText("Read", readStyle, metaW, 1).width;
        const int right = row.x + row.w;
        drawText(cr, "Read", readStyle, {right - textW, y2, textW, 50}, 1, Align::Right);
        const double cx = right - textW - 30, cy = y2 + 21;
        if (!files.empty())
            drawText(cr, files + " ·", metaStyle, {row.x + row.w - metaW, y2, static_cast<int>(cx) - 20 - (row.x + row.w - metaW), 50},
                     1, Align::Right);
        cairo_save(cr);
        gray(cr, kInk);
        cairo_set_line_width(cr, 4);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_move_to(cr, cx - 11, cy);
        cairo_line_to(cr, cx - 3, cy + 8);
        cairo_line_to(cr, cx + 12, cy - 9);
        cairo_stroke(cr);
        cairo_restore(cr);
    } else if (status.empty()) {
        drawText(cr, meta, metaStyle, {row.x + row.w - metaW, y2, metaW, 50}, 1, Align::Right);
    }
    hRule(cr, row.y + row.h - 2, row.x, row.x + row.w);
}

Rect tabRect(Rect bar, int index, int count) {
    const int x0 = bar.x + bar.w * index / count, x1 = bar.x + bar.w * (index + 1) / count;
    return {x0, bar.y, x1 - x0, bar.h};
}

void drawTabBar(cairo_t* cr, Rect bar, const std::vector<std::string>& tabs, int active) {
    fillRect(cr, bar, 255);
    hRule(cr, bar.y, bar.x, bar.x + bar.w, 190);
    for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
        Rect r = tabRect(bar, i, static_cast<int>(tabs.size()));
        const bool on = i == active;
        centredText(cr, tabs[i], {kSans, 8, on ? 700 : 400, false, on ? kInk : kSecondary}, r);
        if (on) fillRect(cr, {r.x + r.w / 2 - 40, bar.y + 2, 80, 6}, kInk);
    }
}

std::vector<Rect> chipRects(Rect area, const std::vector<std::string>& labels) {
    std::vector<Rect> out;
    int x = area.x;
    for (const auto& l : labels) {
        const int w = measureText(l, kChipStyle, area.w, 1).width + 2 * kChipPad;
        if (x + w > area.x + area.w) break;
        out.push_back({x, area.y, w, area.h});
        x += w + kChipGap;
    }
    return out;
}

void drawChips(cairo_t* cr, Rect area, const std::vector<std::string>& labels, int active) {
    fillRect(cr, area, 255);
    auto rects = chipRects(area, labels);
    for (size_t i = 0; i < rects.size(); ++i) {
        const Rect r = rects[i];
        const bool on = static_cast<int>(i) == active;
        gray(cr, on ? kInk : 70);
        roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, r.h / 2.0);
        if (on) {
            cairo_fill(cr);
        } else {
            cairo_set_line_width(cr, 3.5);
            cairo_stroke(cr);
        }
        TextStyle st = kChipStyle;
        st.gray = on ? 255 : kInk;
        centredText(cr, labels[i], st, r);
    }
}

void drawBanner(cairo_t* cr, Rect r, const UserError& e) {
    fillRect(cr, r, 235);
    fillRect(cr, {r.x, r.y, 8, r.h}, kInk);
    const int x = r.x + kMargin, w = r.w - 2 * kMargin;
    TextResult m = drawText(cr, e.message, {kSans, 8, 500}, {x, r.y + 18, w, r.h - 60}, 2);
    if (!e.details.empty())
        drawText(cr, "Details: " + e.details, {kSans, 6, 400, false, kSecondary}, {x, r.y + 18 + m.height + 8, w, 40}, 1);
}

void drawToggle(cairo_t* cr, Rect r, bool on) {
    fillRect(cr, r, 255);
    const double h = std::min(r.h, 64), w = std::min(r.w, 112);
    const double x = r.x + r.w - w, y = r.y + (r.h - h) / 2;
    gray(cr, on ? kInk : 65);
    roundedRect(cr, x, y, w, h, h / 2);
    if (on) {
        cairo_fill(cr);
    } else {
        cairo_set_line_width(cr, 3.5);
        cairo_stroke(cr);
    }
    const double knob = h - 14;
    gray(cr, on ? 255 : 85);
    cairo_arc(cr, on ? x + w - 7 - knob / 2 : x + 7 + knob / 2, y + h / 2, knob / 2, 0, 6.2832);
    cairo_fill(cr);
}

void drawButton(cairo_t* cr, Rect r, const std::string& label, bool primary) {
    fillRect(cr, r, 255);
    gray(cr, primary ? kInk : 45);
    roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, 14);
    if (primary) {
        cairo_fill(cr);
    } else {
        cairo_set_line_width(cr, 3.5);
        cairo_stroke(cr);
    }
    centredText(cr, label, {kSans, 8.5, 700, false, static_cast<uint8_t>(primary ? 255 : kInk)}, r);
}

void drawPageIndicator(cairo_t* cr, Rect r, int page, int pages) {
    fillRect(cr, r, 255);
    if (pages <= 1) return;
    centredText(cr, std::to_string(page + 1) + " / " + std::to_string(pages), {kSans, 6.5, 400, false, kTertiary}, r);
}

void drawJumpIndicator(cairo_t* cr, Rect r, int page, int pages) {
    fillRect(cr, r, 255);
    if (pages <= 1) return;
    const std::string label = std::to_string(page + 1) + " / " + std::to_string(pages) + "  \u203A";
    const int w = 240, h = r.h - 12;
    const Rect pill{r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h};
    gray(cr, 80);
    cairo_set_line_width(cr, 2.5);
    roundedRect(cr, pill.x + 1, pill.y + 1, pill.w - 2, pill.h - 2, pill.h / 2.0);
    cairo_stroke(cr);
    centredText(cr, label, {kSans, 6.5, 500, false, kInk}, pill);
}

void drawSectionHeading(cairo_t* cr, Rect r, const std::string& label) {
    fillRect(cr, r, 255);
    centredText(cr, label, {kSans, 8, 700, false, kInk}, {r.x, r.y + 24, r.w, r.h - 24}, Align::Left);
}

std::vector<Rect> segmentRects(Rect r, size_t count) {
    std::vector<Rect> out;
    if (count == 0) return out;
    const int w = r.w / static_cast<int>(count);
    for (size_t i = 0; i < count; ++i) out.push_back({r.x + static_cast<int>(i) * w, r.y, w, r.h});
    return out;
}

void drawSegments(cairo_t* cr, Rect r, const std::vector<std::string>& labels, int active) {
    fillRect(cr, r, 255);
    const auto rects = segmentRects(r, labels.size());
    const double radius = r.h / 2.0;
    gray(cr, kInk);
    if (active >= 0 && active < static_cast<int>(rects.size())) {  // the active half, its outer end rounded
        const Rect a = rects[static_cast<size_t>(active)];
        cairo_save(cr);
        roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, radius);
        cairo_clip(cr);
        cairo_rectangle(cr, a.x, a.y, a.w, a.h);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    cairo_set_line_width(cr, 3);
    roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, radius);
    cairo_stroke(cr);
    for (size_t i = 0; i < rects.size(); ++i) {
        const bool on = static_cast<int>(i) == active;
        centredText(cr, labels[i], {kSans, 8, on ? 700 : 400, false, static_cast<uint8_t>(on ? 255 : kInk)}, rects[i]);
    }
}

void drawToast(cairo_t* cr, Rect r, const std::string& text) {
    gray(cr, 40);
    roundedRect(cr, r.x, r.y, r.w, r.h, r.h / 2.0);
    cairo_fill(cr);
    centredText(cr, text, {kSans, 8, 500, false, 255}, {r.x + 40, r.y, r.w - 80, r.h});
}

std::string noteSyncMark(const AnnotationRecord& a) {
    if (a.conflict) return "conflict — Zotero's version kept";
    if (a.localOnly) return "on the Kindle only";
    if (a.dirty) return "not synced yet";
    return {};
}

Rect noteRowButtonRect(Rect row, int i) {
    constexpr int w = 200, h = 64, gap = 16;
    return {row.x + row.w - 2 * w - gap + i * (w + gap), row.y + row.h - h - 14, w, h};
}

namespace {

// An ink annotation's strokes, fitted into `box` (Zotero's PDF points, y up). Height used, or 0.
int drawInkPreview(cairo_t* cr, Rect box, const std::string& position) {
    std::vector<std::vector<std::pair<double, double>>> paths;
    double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
    try {
        const auto pos = nlohmann::json::parse(position);
        for (const auto& xy : pos.value("paths", nlohmann::json::array())) {
            std::vector<std::pair<double, double>> path;
            for (size_t i = 0; i + 1 < xy.size(); i += 2) {
                const double x = xy[i].get<double>(), y = xy[i + 1].get<double>();
                path.push_back({x, y});
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            if (!path.empty()) paths.push_back(std::move(path));
        }
    } catch (...) {
        return 0;
    }
    if (paths.empty()) return 0;
    const double w = std::max(1.0, x1 - x0), h = std::max(1.0, y1 - y0);
    // At most about the size on a page (1 pt ~ 4 px at 300 ppi): a dot stays a dot.
    const double s = std::min({box.w / w, box.h / h, 3.0});
    const int usedH = static_cast<int>(std::ceil(h * s));
    gray(cr, theme::kInk);
    cairo_set_line_width(cr, 3);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (const auto& path : paths) {
        std::vector<StrokeVec2> pts;
        pts.reserve(path.size());
        for (const auto& pt : path) pts.push_back({box.x + (pt.first - x0) * s, box.y + (y1 - pt.second) * s});  // y up -> down
        if (pts.empty()) continue;
        cairo_move_to(cr, pts[0].x, pts[0].y);
        if (pts.size() == 1) {
            cairo_rel_line_to(cr, 0.1, 0);
        } else {
            for (const auto& seg : buildSmoothStrokePath(pts)) {
                if (seg.line) cairo_line_to(cr, seg.end.x, seg.end.y);
                else cairo_curve_to(cr, seg.c1.x, seg.c1.y, seg.c2.x, seg.c2.y, seg.end.x, seg.end.y);
            }
        }
    }
    cairo_stroke(cr);
    return usedH;
}

}  // namespace

std::string noteRowTags(const AnnotationRecord& a) {
    std::string out;
    for (const auto& t : a.tags) out += (out.empty() ? "#" : " · #") + t;
    return out;
}

std::string noteRowLabel(const AnnotationRecord& a) {
    const char* kind = a.type == "image" ? "Area" : a.type == "note" ? "Note" : nullptr;
    if (!kind) return "";
    return a.pageLabel.empty() ? std::string(kind) : std::string(kind) + " · p. " + a.pageLabel;
}

std::string noteRowQuietLine(const AnnotationRecord& a, const std::string& author) {
    const std::string tags = noteRowTags(a);
    if (author.empty()) return tags;
    return "by " + author + (tags.empty() ? "" : " · " + tags);
}

void drawNoteRow(cairo_t* cr, Rect r, const AnnotationRecord& a, bool conflictButtons, const std::string& author,
                 std::optional<uint32_t> markColour) {
    fillRect(cr, r, 255);
    if (markColour) {  // a color screen: the annotation's Zotero colour
        const uint32_t v = *markColour;
        cairo_set_source_rgb(cr, (v >> 16) / 255.0, ((v >> 8) & 0xff) / 255.0, (v & 0xff) / 255.0);
        cairo_rectangle(cr, r.x, r.y + 20, 8, r.h - 40);
        cairo_fill(cr);
    } else {
        fillRect(cr, {r.x, r.y + 20, 8, r.h - 40}, a.type == "note" ? kTertiary : kSecondary);
    }
    const std::string mark = noteSyncMark(a);
    const std::string tags = noteRowQuietLine(a, author);
    constexpr int kTagsH = 44;
    const int tx = r.x + 34, tw = r.w - 34 - 120;
    // Room for the mark (and a conflict's buttons), and the tags' line under the comment.
    const int bottom = r.y + r.h - (mark.empty() ? 14 : 70) - (tags.empty() ? 0 : kTagsH);
    int y = r.y + 18;
    if (!a.text.empty()) {
        int lines = mark.empty() ? 3 : a.comment.empty() ? 2 : 1;  // a marked row keeps room for its comment
        if (!tags.empty() && !a.comment.empty()) lines = std::max(1, lines - 1);
        TextResult t = drawText(cr, a.text, {kSerif, 8.5, 400}, {tx, y, tw, std::min(132, bottom - y)}, lines);
        y += t.height + 8;
    } else if (a.type == "ink") {  // handwriting: the strokes themselves, small
        const int boxH = std::min(mark.empty() ? 150 : 90, bottom - y - (a.comment.empty() ? 0 : 44));
        if (const int used = boxH > 20 ? drawInkPreview(cr, {tx, y, std::min(tw, 900), boxH}, a.position) : 0)
            y += used + 8;
        else
            y += drawText(cr, "Handwriting", {kSans, 8, 400, true, kSecondary}, {tx, y, tw, 50}, 1).height + 8;
    } else if (a.type == "image" || a.type == "note") {
        y += drawText(cr, noteRowLabel(a), {kSans, 8, 400, true, kSecondary}, {tx, y, tw, 50}, 1).height + 8;
    }
    if (!a.comment.empty() && bottom - y >= 36)
        y += drawText(cr, a.comment, {kSans, 7, 400, false, kSecondary}, {tx, y, tw, bottom - y}, mark.empty() && tags.empty() ? 2 : 1)
                 .height + 6;
    if (!tags.empty())  // a quiet line: "by Anna · #method · #to-cite"
        drawText(cr, tags, {kSans, 6.5, 400, false, kTertiary}, {tx, std::min(y, bottom), tw, kTagsH}, 1);
    if (!a.pageLabel.empty())
        drawText(cr, "p. " + a.pageLabel, {kSans, 6.5, 400, false, kTertiary}, {r.x + r.w - 110, r.y + 20, 110, 40}, 1,
                 Align::Right);
    if (!mark.empty()) {
        const int markW = a.conflict && conflictButtons ? noteRowButtonRect(r, 0).x - tx - 20 : tw;
        drawText(cr, mark, {kSans, 6.5, a.conflict ? 700 : 500, false, kSecondary}, {tx, r.y + r.h - 64, markW, 44}, 1);
    }
    if (a.conflict && conflictButtons) {
        drawButton(cr, noteRowButtonRect(r, 0), "Re-apply", false);
        drawButton(cr, noteRowButtonRect(r, 1), "Discard", false);
    }
    hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
}

Rect headerBackRect() { return {0, 0, 150, kHeaderH}; }

void drawHeader(cairo_t* cr, const std::string& title, bool back, int rightReserve) {
    fillRect(cr, {0, 0, metrics().width, kHeaderH}, 255);
    int x = kMargin;
    if (back) {
        gray(cr, kInk);
        cairo_set_line_width(cr, 6);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_move_to(cr, kMargin + 26, 52);
        cairo_line_to(cr, kMargin + 4, 74);
        cairo_line_to(cr, kMargin + 26, 96);
        cairo_stroke(cr);
        x = kMargin + 64;
    }
    drawText(cr, title, {kSans, back ? 13.0 : 17.0, 700},
             {x, back ? 40 : 18, metrics().width - x - kMargin - rightReserve, 100}, 1);
}

namespace {
constexpr int kRowCountW = 160;  // the count's column, right of the marks (and the "›")
constexpr int kRowMarkW = 60;    // a mark's slot
}  // namespace

// Fixed columns, so marks line up down a list: the pin's slot just left of the count, the
// kept arrow's slot left of that (the pin's then stays empty on an unpinned row).
std::vector<Rect> collectionRowMarks(Rect r, bool pinned, bool kept) {
    std::vector<Rect> out;
    const int pinX = r.x + r.w - kRowCountW - 40 - kRowMarkW;
    if (kept) out.push_back({pinX - kRowMarkW, r.y + r.h / 2 - 30, kRowMarkW, 60});
    if (pinned) out.push_back({pinX, r.y + r.h / 2 - 30, kRowMarkW, 60});
    return out;
}

Rect collectionRowNameRect(Rect r, bool pinned, bool kept) {
    const int tx = r.x + 112;
    const int slots = kept ? 2 : pinned ? 1 : 0;
    return {tx, r.y, r.w - (tx - r.x) - kRowCountW - 40 - kRowMarkW * slots, r.h};
}

void drawCollectionRow(cairo_t* cr, Rect r, const std::string& name, int64_t items, bool hasChildren, bool pinned,
                       const std::string& note, bool kept) {
    fillRect(cr, r, 255);
    // Folder glyph.
    gray(cr, kSecondary);
    cairo_set_line_width(cr, 4);
    const double fx = r.x + 6, fy = r.y + r.h / 2.0 - 26;
    cairo_move_to(cr, fx, fy + 8);
    cairo_line_to(cr, fx + 22, fy + 8);
    cairo_line_to(cr, fx + 30, fy + 16);
    cairo_line_to(cr, fx + 62, fy + 16);
    cairo_line_to(cr, fx + 62, fy + 52);
    cairo_line_to(cr, fx, fy + 52);
    cairo_close_path(cr);
    cairo_stroke(cr);
    const Rect nameBox = collectionRowNameRect(r, pinned, kept);
    const int tx = nameBox.x, nameW = nameBox.w, countW = kRowCountW;
    if (note.empty()) {
        centredText(cr, name.empty() ? "Untitled" : name, {kSans, 9.5, 500}, {tx, r.y, nameW, r.h}, Align::Left);
    } else {
        centredText(cr, name.empty() ? "Untitled" : name, {kSans, 9.5, 500}, {tx, r.y + 8, nameW, r.h / 2}, Align::Left);
        centredText(cr, note, {kSans, 7, 400, false, kSecondary}, {tx, r.y + r.h / 2 - 4, nameW, r.h / 2 - 10}, Align::Left);
    }
    const auto marks = collectionRowMarks(r, pinned, kept);
    if (kept) {  // a download arrow onto a tray, the pin's size
        const Rect m = marks.front();
        const double cx = m.x + m.w / 2.0, cy = m.y + m.h / 2.0;
        gray(cr, kInk);
        cairo_save(cr);
        cairo_set_line_width(cr, 4);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_move_to(cr, cx, cy - 19);
        cairo_line_to(cr, cx, cy + 6);
        cairo_stroke(cr);
        cairo_move_to(cr, cx - 10, cy - 4);
        cairo_line_to(cr, cx, cy + 6);
        cairo_line_to(cr, cx + 10, cy - 4);
        cairo_stroke(cr);
        cairo_move_to(cr, cx - 15, cy + 18);
        cairo_line_to(cr, cx + 15, cy + 18);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
    if (pinned) {  // a pushpin: round head, short needle, slanted
        const double px = marks.back().x + 30, py = r.y + r.h / 2.0;
        gray(cr, kInk);
        cairo_save(cr);
        cairo_translate(cr, px, py);
        cairo_rotate(cr, 0.6);
        cairo_rectangle(cr, -9, -20, 18, 16);
        cairo_fill(cr);
        cairo_rectangle(cr, -15, -6, 30, 6);
        cairo_fill(cr);
        cairo_set_line_width(cr, 3);
        cairo_move_to(cr, 0, 0);
        cairo_line_to(cr, 0, 18);
        cairo_stroke(cr);
        cairo_restore(cr);
    }
    centredText(cr, thousandsOf(items), {kSans, 7.5, 400, false, kTertiary}, {r.x + r.w - countW - 40, r.y, countW, r.h},
                Align::Right);
    if (hasChildren) centredText(cr, "›", {kSans, 12, 400, false, kSecondary}, {r.x + r.w - 30, r.y, 30, r.h}, Align::Right);
    hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
}

void drawGroupRow(cairo_t* cr, Rect r, const std::string& name, int64_t items) {
    fillRect(cr, r, 255);
    // Two people, the folder glyph's size and pen: a head and shoulders in front, another behind.
    gray(cr, kSecondary);
    cairo_save(cr);
    cairo_set_line_width(cr, 4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double fx = r.x + 6, fy = r.y + r.h / 2.0 - 26;
    cairo_new_path(cr);
    cairo_arc(cr, fx + 20, fy + 17, 8, 0, 2 * 3.14159265);  // behind: head
    cairo_stroke(cr);
    cairo_arc(cr, fx + 20, fy + 44, 15, 3.14159265, 1.5 * 3.14159265 + 0.35);  // its shoulder, cut by the other's
    cairo_stroke(cr);
    cairo_new_path(cr);
    cairo_arc(cr, fx + 40, fy + 22, 10, 0, 2 * 3.14159265);  // in front: head
    cairo_stroke(cr);
    cairo_move_to(cr, fx + 20, fy + 52);
    cairo_arc(cr, fx + 40, fy + 52, 20, 3.14159265, 2 * 3.14159265);  // shoulders
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_restore(cr);
    const Rect nameBox = collectionRowNameRect(r, false, false);
    centredText(cr, name.empty() ? "Untitled" : name, {kSans, 9.5, 500}, {nameBox.x, r.y, nameBox.w, r.h}, Align::Left);
    centredText(cr, thousandsOf(items), {kSans, 7.5, 400, false, kTertiary}, {r.x + r.w - kRowCountW - 40, r.y, kRowCountW, r.h},
                Align::Right);
    centredText(cr, "›", {kSans, 12, 400, false, kSecondary}, {r.x + r.w - 30, r.y, 30, r.h}, Align::Right);
    hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
}

}  // namespace zk
