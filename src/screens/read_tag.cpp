#include "screens/read_tag.h"

#include <glib.h>

#include <algorithm>

#include "screens/search.h"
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
constexpr int kNoteH = 130, kLineH = 110, kTags = 500;

std::string folded(const std::string& s) {
    gchar* f = g_utf8_casefold(s.c_str(), -1);
    std::string out = f ? f : "";
    g_free(f);
    return out;
}

std::string trimmed(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

std::vector<std::string> splitWords(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n') ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool isWordBoundary(const std::string& s, size_t pos) {
    if (pos == 0) return true;
    const char prev = s[pos - 1];
    return prev == ' ' || prev == '-' || prev == '_' || prev == '/' || prev == '.' || prev == ':' || prev == ',' ||
           prev == '(' || prev == '[';
}

bool hasWordStart(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + 1))
        if (isWordBoundary(haystack, pos)) return true;
    return false;
}

// Case-insensitive multi-word tag filter that prioritizes exact-case and word-start matches,
// preserving the caller's original ordering (recency / usage) within each priority tier.
std::vector<std::pair<std::string, int64_t>> rankTags(const std::vector<std::pair<std::string, int64_t>>& tags,
                                                      const std::string& rawQuery, bool excludeExact = false) {
    const std::string q = trimmed(rawQuery);
    std::vector<std::pair<std::string, int64_t>> out;
    if (q.empty()) {
        for (const auto& t : tags)
            if (!excludeExact || t.first != rawQuery) out.push_back(t);
        return out;
    }
    const std::string fq = folded(q);
    const std::vector<std::string> rawTokens = splitWords(q);
    std::vector<std::string> foldTokens;
    foldTokens.reserve(rawTokens.size());
    for (const auto& tok : rawTokens) foldTokens.push_back(folded(tok));

    struct Scored {
        int rank;
        size_t index;
    };
    std::vector<Scored> scored;
    for (size_t idx = 0; idx < tags.size(); ++idx) {
        const std::string& name = tags[idx].first;
        if (excludeExact && name == q) continue;
        const std::string fn = folded(name);
        bool allFolded = true;
        for (const auto& tok : foldTokens)
            if (fn.find(tok) == std::string::npos) {
                allFolded = false;
                break;
            }
        if (!allFolded) continue;

        bool allExact = true;
        for (const auto& tok : rawTokens)
            if (name.find(tok) == std::string::npos) {
                allExact = false;
                break;
            }

        int rank = 9;
        if (name == q) rank = 0;
        else if (fn == fq) rank = 1;
        else if (name.rfind(q, 0) == 0) rank = 2;
        else if (hasWordStart(name, q)) rank = 3;
        else if (name.find(q) != std::string::npos) rank = 4;
        else if (allExact) rank = 5;
        else if (fn.rfind(fq, 0) == 0) rank = 6;
        else if (hasWordStart(fn, fq)) rank = 7;
        else if (fn.find(fq) != std::string::npos) rank = 8;
        scored.push_back({rank, idx});
    }
    std::stable_sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) { return a.rank < b.rank; });
    out.reserve(scored.size());
    for (const auto& s : scored) out.push_back(tags[s.index]);
    return out;
}

std::vector<Rect> listRects(size_t count, int bottom) {
    std::vector<Rect> out;
    for (size_t i = 0; i < count; ++i) {
        const int y = kHeaderH + kNoteH + static_cast<int>(i) * kLineH;
        if (y + kLineH > bottom) break;
        out.push_back({kMargin, y, W() - 2 * kMargin, kLineH});
    }
    return out;
}

// The field (`field`, or `placeholder` greyed when empty), the note under it, and the tags.
void drawTagList(cairo_t* cr, const TextField& field, const std::string& placeholder, const std::string& note,
                 const std::vector<std::pair<std::string, int64_t>>& shown, size_t startIdx,
                 const std::vector<Rect>& rects, const std::string& unit = "item", Rect customField = {},
                 const std::string& pageLabel = "",
                 const std::function<bool(const std::string&)>& isChecked = nullptr) {
    fillRect(cr, {0, 0, W(), H()}, 255);
    drawHeader(cr, "", true);
    const Rect f = customField.empty() ? SearchScreen::fieldRect() : customField;
    gray(cr, kInk);
    cairo_set_line_width(cr, 3);
    roundedRect(cr, f.x + 1.5, f.y + 1.5, f.w - 3, f.h - 3, f.h / 2.0);
    cairo_stroke(cr);
    const bool empty = field.text().empty();
    const Rect textBox{f.x + 50, f.y, f.w - 80, f.h};
    if (empty) centredText(cr, placeholder, {kSans, 9, 400, false, kTertiary}, textBox, Align::Left);
    else drawEditableSingleLine(cr, field, {kSans, 9, 400, false, kInk}, textBox, true);
    const int pageW = pageLabel.empty() ? 0 : 140;
    drawText(cr, note, {kSans, 7.5, 400, false, kSecondary}, {kMargin, kHeaderH + 20, W() - 2 * kMargin - pageW, kNoteH - 30},
             2);
    if (!pageLabel.empty()) {
        centredText(cr, pageLabel, {kSans, 7, 500, false, kTertiary},
                    {W() - kMargin - pageW, kHeaderH + 20, pageW, 46}, Align::Right);
    }
    for (size_t i = 0; i < rects.size() && startIdx + i < shown.size(); ++i) {
        const Rect r = rects[i];
        const auto& entry = shown[startIdx + i];
        const bool checked = isChecked && isChecked(entry.first);
        if (checked) {
            centredText(cr, "✓", {kSans, 9.5, 700, false, kInk}, {r.x, r.y, 44, r.h}, Align::Left);
            centredText(cr, entry.first, {kSans, 9, 700, false, kInk}, {r.x + 44, r.y, r.w - 244, r.h}, Align::Left);
            centredText(cr, "Remove", {kSans, 7, 500, false, kSecondary}, {r.x + r.w - 200, r.y, 200, r.h}, Align::Right);
        } else {
            centredText(cr, entry.first, {kSans, 9, 500}, {r.x, r.y, r.w - 200, r.h}, Align::Left);
            if (entry.second > 0)
                centredText(cr, std::to_string(entry.second) + " " + unit + (entry.second == 1 ? "" : "s"),
                            {kSans, 7, 400, false, kTertiary}, {r.x + r.w - 200, r.y, 200, r.h}, Align::Right);
        }
        hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
    }
}

}  // namespace

void ReadTagScreen::onShow(Nav& nav) {
    field_.setText(nav.library().readTag());
    tags_ = nav.library().topTags(kTags);
    filter();
    nav.keyboard().show(KeyboardMode::Handwriting);
    const Rect kb = nav.keyboard().bounds();
    bottom_ = kb.empty() ? H() : kb.y;
}

void ReadTagScreen::filter() {
    shown_ = rankTags(tags_, field_.text(), true);
}

std::vector<Rect> ReadTagScreen::suggestionRects() const { return listRects(shown_.size(), bottom_); }

void ReadTagScreen::save(const std::string& tag, Nav& nav) {
    nav.library().setReadTag(tag);
    leave(nav);
}

void ReadTagScreen::leave(Nav& nav) {
    nav.keyboard().hide();
    nav.pop();
}

void ReadTagScreen::onKey(const KeyEvent& k, Nav& nav) {
    if (k.code == KeyEvent::Code::Escape) return leave(nav);
    if (k.code == KeyEvent::Code::Return) return save(field_.text(), nav);
    const bool wasEmpty = field_.text().empty();
    field_.apply(k);
    filter();
    const bool becameEmpty = !wasEmpty && field_.text().empty();
    nav.damage({0, 0, W(), bottom_}, becameEmpty ? Waveform::Ui : Waveform::Fast);
}

bool ReadTagScreen::dragsAtOnceFrom(Point at) const { return SearchScreen::fieldRect().contains(at); }

void ReadTagScreen::draw(Canvas& canvas) {
    drawTagList(canvas.cr(), field_, kDefaultReadTag,
                "Items with this Zotero tag show as read. Mark as read adds it. Return keeps it.", shown_, 0, suggestionRects());
}

void ReadTagScreen::onGesture(const Gesture& g, Nav& nav) {
    const Rect f = SearchScreen::fieldRect();
    const Rect textBox{f.x + 50, f.y, f.w - 80, f.h};
    if ((g.type == GestureType::DragStart || g.type == GestureType::DragMove || g.type == GestureType::DragEnd) &&
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, f, f, nav)) {
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (f.contains(g.pos)) {
        const Rect kbBefore = nav.keyboard().bounds();
        nav.keyboard().show(KeyboardMode::Handwriting);
        const Rect kb = nav.keyboard().bounds();
        bottom_ = kb.empty() ? H() : kb.y;
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, f, f, nav);
        if (kbBefore != kb || field_.text().empty()) nav.redrawAll(Waveform::Quality);
        return;
    }
    if (headerBackRect().contains(g.pos)) return leave(nav);
    const auto rects = suggestionRects();
    for (size_t i = 0; i < rects.size(); ++i)
        if (rects[i].contains(g.pos)) return save(shown_[i].first, nav);
}

TagPickerScreen::Options annotationTagFilter(const std::string& attachmentKey, bool reading) {
    TagPickerScreen::Options o;
    o.source = [attachmentKey](Library& lib) { return lib.annotationTags(attachmentKey); };
    o.note = "Show only the highlights and notes with this tag.";
    o.unit = "note";
    o.reading = reading;
    return o;
}

// ---- the Tag filter's picker ------------------------------------------------------------------

bool TagPickerScreen::isSelected(const std::string& tag) const {
    return std::find(selected_.begin(), selected_.end(), tag) != selected_.end();
}

Rect TagPickerScreen::doneRect() const {
    if (!multiSelect()) return {};
    return {W() - kMargin - 126, 0, 126, kHeaderH};
}

Rect TagPickerScreen::fieldRect() const {
    Rect f = SearchScreen::fieldRect();
    if (multiSelect()) f.w = std::max(180, doneRect().x - 16 - f.x);
    return f;
}

void TagPickerScreen::onShow(Nav& nav) {
    selected_ = options_.selected;
    auto loaded = options_.source ? options_.source(nav.library()) : nav.library().topTags(1 << 20);
    if (multiSelect() && !selected_.empty()) {
        // Pin already-attached tags at the top so they can always be seen and removed, even when
        // they didn't fit in the highlight card's tag strip.
        tags_.clear();
        tags_.reserve(loaded.size() + selected_.size());
        auto countOf = [&](const std::string& t) -> int64_t {
            for (const auto& e : loaded)
                if (e.first == t) return e.second;
            return 0;
        };
        for (const auto& t : selected_) tags_.emplace_back(t, countOf(t));
        for (auto& e : loaded)
            if (!isSelected(e.first)) tags_.push_back(std::move(e));
    } else {
        tags_ = std::move(loaded);
    }
    page_ = 0;
    filter();
    nav.keyboard().show(KeyboardMode::Handwriting);
    const Rect kb = nav.keyboard().bounds();
    bottom_ = kb.empty() ? H() : kb.y;
}

void TagPickerScreen::filter() {
    shown_ = rankTags(tags_, field_.text(), false);
    page_ = 0;
}

int TagPickerScreen::pageSize() const {
    const int skip = newTag().empty() ? 0 : 1;
    const int avail = std::max(0, (bottom_ - (kHeaderH + kNoteH)) / kLineH - skip);
    return std::max(1, avail);
}

int TagPickerScreen::pageCount() const {
    if (shown_.empty()) return 1;
    const int ps = pageSize();
    return static_cast<int>((shown_.size() + static_cast<size_t>(ps) - 1) / static_cast<size_t>(ps));
}

size_t TagPickerScreen::pageStart() const {
    const int p = std::clamp(page_, 0, std::max(0, pageCount() - 1));
    return static_cast<size_t>(p) * static_cast<size_t>(pageSize());
}

std::string TagPickerScreen::newTag() const {
    if (!options_.addNew) return "";
    const std::string t = trimmed(field_.text());
    if (t.empty()) return "";
    for (const auto& s : tags_)
        if (s.first == t) return "";
    return t;
}

Rect TagPickerScreen::addRect() const {
    if (newTag().empty()) return {};
    const auto r = listRects(1, bottom_);
    return r.empty() ? Rect{} : r[0];
}

std::vector<Rect> TagPickerScreen::suggestionRects() const {
    const size_t skip = newTag().empty() ? 0 : 1;
    const size_t start = pageStart();
    const size_t rem = start < shown_.size() ? shown_.size() - start : 0;
    auto rects = listRects(rem + skip, bottom_);
    rects.erase(rects.begin(), rects.begin() + static_cast<long>(std::min(skip, rects.size())));
    return rects;
}

void TagPickerScreen::choose(const std::string& tag, Nav& nav, bool fromNew) {
    const std::string t = tag;
    if (multiSelect()) {
        const bool nextOn = fromNew ? true : !isSelected(t);
        auto updated = options_.onToggle(t, nextOn);
        if (!updated) return leave(nav);
        selected_ = std::move(*updated);
        if (nextOn && std::none_of(tags_.begin(), tags_.end(), [&](const auto& e) { return e.first == t; }))
            tags_.insert(tags_.begin(), {t, 0});
        if (fromNew) {
            field_.setText("");
            filter();
        }
        nav.damage({0, 0, W(), bottom_}, Waveform::Ui);
        return;
    }
    if (chosen_) chosen_(t);
    leave(nav);
}

void TagPickerScreen::leave(Nav& nav) {
    nav.keyboard().hide();
    nav.pop();
}

void TagPickerScreen::onKey(const KeyEvent& k, Nav& nav) {
    if (k.code == KeyEvent::Code::Escape) return leave(nav);
    if (k.code == KeyEvent::Code::Return) {
        if (options_.addNew && !trimmed(field_.text()).empty()) return choose(trimmed(field_.text()), nav, true);
        if (!shown_.empty()) choose(shown_[pageStart()].first, nav, false);
        return;
    }
    const bool wasEmpty = field_.text().empty();
    field_.apply(k);
    filter();
    const bool becameEmpty = !wasEmpty && field_.text().empty();
    nav.damage({0, 0, W(), bottom_}, becameEmpty ? Waveform::Ui : Waveform::Fast);
}

bool TagPickerScreen::dragsAtOnceFrom(Point at) const { return fieldRect().contains(at); }

void TagPickerScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    const int pages = pageCount();
    const int p = std::clamp(page_, 0, std::max(0, pages - 1));
    const std::string pageLabel = pages > 1 ? std::to_string(p + 1) + " / " + std::to_string(pages) : "";
    auto checkFn = multiSelect() ? std::function<bool(const std::string&)>(
                                       [this](const std::string& t) { return isSelected(t); })
                                 : nullptr;
    drawTagList(cr, field_, options_.placeholder, options_.note, shown_, pageStart(), suggestionRects(), options_.unit,
                fieldRect(), pageLabel, checkFn);
    if (const Rect dr = doneRect(); !dr.empty()) {
        centredText(cr, "Done", {kSans, 8.5, 700, false, kInk}, dr, Align::Right);
    }
    if (const Rect r = addRect(); !r.empty()) {
        centredText(cr, "Add “" + newTag() + "”", {kSans, 9, 700}, {r.x, r.y, r.w, r.h}, Align::Left);
        hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
    } else if (shown_.empty() && !field_.text().empty()) {
        drawText(cr, "No matching tags.", {kSerif, 10, 400, false, kSecondary},
                 {kMargin, kHeaderH + 140, W() - 2 * kMargin, 80}, 1, Align::Center);
    }
}

void TagPickerScreen::onGesture(const Gesture& g, Nav& nav) {
    const Rect f = fieldRect();
    const Rect textBox{f.x + 50, f.y, f.w - 80, f.h};
    if ((g.type == GestureType::DragStart || g.type == GestureType::DragMove || g.type == GestureType::DragEnd) &&
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, f, f, nav)) {
        return;
    }
    if (g.type == GestureType::Swipe && pageCount() > 1) {
        const int delta = (g.dir == Direction::Up || g.dir == Direction::Left) ? 1 : -1;
        const int next = std::clamp(page_ + delta, 0, pageCount() - 1);
        if (next != page_) {
            page_ = next;
            nav.damage({0, kHeaderH, W(), bottom_ - kHeaderH}, Waveform::Ui);
        }
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (f.contains(g.pos)) {
        const Rect kbBefore = nav.keyboard().bounds();
        nav.keyboard().show(KeyboardMode::Handwriting);
        const Rect kb = nav.keyboard().bounds();
        bottom_ = kb.empty() ? H() : kb.y;
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, f, f, nav);
        if (kbBefore != kb || field_.text().empty()) nav.redrawAll(Waveform::Quality);
        return;
    }
    if (headerBackRect().contains(g.pos) || (!doneRect().empty() && doneRect().contains(g.pos))) return leave(nav);
    if (const Rect r = addRect(); !r.empty() && r.contains(g.pos)) return choose(newTag(), nav, true);
    const auto rects = suggestionRects();
    const size_t start = pageStart();
    for (size_t i = 0; i < rects.size() && start + i < shown_.size(); ++i)
        if (rects[i].contains(g.pos)) return choose(shown_[start + i].first, nav, false);
}

}  // namespace zk
