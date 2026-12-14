#include "screens/annotation_bar.h"

#include "platform/device_profile.h"
#include "ui/metrics.h"

#include <algorithm>
#include <set>

#include "docs/document.h"
#include "screens/read_tag.h"
#include "screens/reader.h"
#include "screens/screen.h"
#include "ui/text.h"
#include "ui/text_edit.h"
#include "ui/text_field.h"
#include "ui/paint.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

constexpr int kSide = 40, kGap = 24, kPad = 32, kTopPad = 26, kDotRowH = 104, kButtonH = 80;
constexpr int kShadowX = 5, kShadowY = 6, kMaxCardW = 900;
constexpr int kDotTagGap = 16, kTagBtnGap = 14;
constexpr int kAccentW = 6, kAccentGap = 20, kCommentHintH = 30, kCommentBottomGap = 18;
constexpr int kChipGap = 14, kChipPad = 14, kAddW = 120, kTagIconW = 34;
const TextStyle kChipText{kSans, 7.0, 400, false, kSecondary};
const TextStyle kChipActiveText{kSans, 7.0, 700, false, kInk};
const TextStyle kEditComment{kSerif, 9, 400};
const TextStyle kActionText{kSans, 7.2, 500, false, kInk};

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

void drawCardFrame(cairo_t* cr, Rect outer) {
    const Rect card{outer.x, outer.y, outer.w - kShadowX, outer.h - kShadowY};
    // Quiet E-Ink drop shadow, strictly inside `outer` so partial repaints leave zero residue.
    roundedRect(cr, card.x + kShadowX, card.y + kShadowY, card.w, card.h, 22);
    gray(cr, 224);
    cairo_fill(cr);
    // Crisp white editorial card body.
    roundedRect(cr, card.x + 1.25, card.y + 1.25, card.w - 2.5, card.h - 2.5, 22);
    gray(cr, 255);
    cairo_fill_preserve(cr);
    gray(cr, 45);
    cairo_set_line_width(cr, 2.5);
    cairo_stroke(cr);
}

void drawSmallTagIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.2);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - 10, cy - 9);
    cairo_line_to(cr, cx, cy - 9);
    cairo_line_to(cr, cx + 10, cy + 1);
    cairo_line_to(cr, cx + 1, cy + 10);
    cairo_line_to(cr, cx - 10, cy - 1);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_arc(cr, cx - 5, cy - 4, 1.8, 0, 2 * 3.14159265);
    cairo_fill(cr);
    cairo_restore(cr);
}

void drawActionNoteIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    roundedRect(cr, cx - 12, cy - 12, 24, 24, 4);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - 6, cy - 4);
    cairo_line_to(cr, cx + 6, cy - 4);
    cairo_move_to(cr, cx - 6, cy + 4);
    cairo_line_to(cr, cx + 3, cy + 4);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawActionUnderlineIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    // Crisp U shape + underline bar below.
    cairo_move_to(cr, cx - 7, cy - 11);
    cairo_line_to(cr, cx - 7, cy - 1);
    cairo_arc_negative(cr, cx, cy - 1, 7, 3.14159265, 0);
    cairo_line_to(cr, cx + 7, cy - 11);
    cairo_move_to(cr, cx - 10, cy + 11);
    cairo_line_to(cr, cx + 10, cy + 11);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawActionHighlightIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    // Filled horizontal marker band + crisp nib stroke.
    roundedRect(cr, cx - 11, cy + 4, 22, 7, 2);
    gray(cr, 185);
    cairo_fill(cr);
    gray(cr, g);
    cairo_move_to(cr, cx - 3, cy + 4);
    cairo_line_to(cr, cx + 8, cy - 11);
    cairo_line_to(cr, cx + 12, cy - 7);
    cairo_line_to(cr, cx + 2, cy + 4);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawActionTrashIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - 11, cy - 8);
    cairo_line_to(cr, cx + 11, cy - 8);
    cairo_move_to(cr, cx - 5, cy - 12);
    cairo_line_to(cr, cx + 5, cy - 12);
    roundedRect(cr, cx - 9, cy - 8, 18, 20, 3);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - 3, cy - 3);
    cairo_line_to(cr, cx - 3, cy + 7);
    cairo_move_to(cr, cx + 3, cy - 3);
    cairo_line_to(cr, cx + 3, cy + 7);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawActionSearchIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    cairo_set_line_width(cr, 2.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_arc(cr, cx - 2, cy - 2, 8.5, 0, 2 * 3.14159265);
    cairo_move_to(cr, cx + 4.5, cy + 4.5);
    cairo_line_to(cr, cx + 11, cy + 11);
    cairo_stroke(cr);
    cairo_restore(cr);
}

void drawActionMoreIcon(cairo_t* cr, double cx, double cy, uint8_t g) {
    cairo_save(cr);
    gray(cr, g);
    for (int i = -1; i <= 1; ++i) {
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx + i * 8, cy, 2.4, 0, 2 * 3.14159265);
    }
    cairo_fill(cr);
    cairo_restore(cr);
}

}  // namespace

// ---- the tag row ------------------------------------------------------------------------------

TagRow::TagRow(std::vector<std::string> chips, std::vector<std::string> on) : on_(std::move(on)) { setChips(std::move(chips)); }

void TagRow::setChips(std::vector<std::string> chips) {
    chips_ = std::move(chips);
    if (chips_.size() > kChips) chips_.resize(kChips);
    if (!rect_.empty()) place(rect_);
}

bool TagRow::isOn(const std::string& tag) const { return has(on_, tag); }

void TagRow::setOn(std::vector<std::string> on) {
    on_ = std::move(on);
    if (!rect_.empty()) place(rect_);
}

void TagRow::place(Rect row) {
    rect_ = row;
    chipRects_.clear();
    const int n = static_cast<int>(chips_.size());
    int hiddenOn = 0;
    for (const auto& t : on_)
        if (!has(chips_, t)) ++hiddenOn;
    const std::string addLabel = hiddenOn > 0 ? "+ Tag (+" + std::to_string(hiddenOn) + ")" : "+ Tag";
    const int addNeed = hiddenOn > 0 ? std::max(kAddW, measureText(addLabel, {kSans, 7.0, 700}, 400, 1).width + 18) : kAddW;
    const int addW = std::min(addNeed, row.w);
    if (n == 0) {
        addRect_ = {row.x, row.y, addW, row.h};
        return;
    }
    // Right-aligned "+ Tag" (with "+N" overflow badge if more attached tags exist); inline tags flow left.
    addRect_ = {row.x + row.w - addW, row.y, addW, row.h};
    const int startX = row.x + kTagIconW;
    const int room = std::max(0, addRect_.x - startX - kChipGap);
    const int share = n > 0 ? std::max(1, (room - (n - 1) * kChipGap) / n) : room;
    int x = startX;
    for (const auto& c : chips_) {
        const bool active = isOn(c);
        const int natural = measureText("#" + c + (active ? " ×" : ""), active ? kChipActiveText : kChipText, 4000, 1).width +
                            2 * kChipPad;
        const int w = std::clamp(natural, std::min(72, share), share);
        chipRects_.push_back({x, row.y, w, row.h});
        x += w + kChipGap;
    }
}

void TagRow::draw(cairo_t* cr) const {
    if (!chips_.empty()) drawSmallTagIcon(cr, rect_.x + 12, rect_.y + rect_.h / 2.0, kSecondary);
    for (size_t i = 0; i < chipRects_.size(); ++i) {
        const Rect r = chipRects_[i];
        const bool active = isOn(chips_[i]);
        const std::string tagText = "#" + chips_[i];
        if (active) {
            const int xW = measureText(" ×", {kSans, 6.5, 400, false, kTertiary}, 100, 1).width;
            const int avail = std::max(20, r.w - xW - 4);
            const TextResult m = measureText(tagText, kChipActiveText, avail, 1);
            const int ty = r.y + (r.h - m.height) / 2;
            const int tx = r.x + std::max(0, (r.w - (m.width + xW)) / 2);
            drawText(cr, tagText, kChipActiveText, {tx, ty, avail, m.height + 4}, 1, Align::Left);
            // Crisp dark ink underline marks assigned tags cleanly without bulky pills.
            fillRect(cr, {tx, ty + m.height + 2, std::min(m.width, avail), 3}, kInk);
            drawText(cr, " ×", {kSans, 6.5, 400, false, kTertiary}, {tx + std::min(m.width, avail), ty + 1, xW + 4, m.height + 4},
                     1, Align::Left);
        } else {
            centredText(cr, tagText, kChipText, r, Align::Center);
        }
    }
    int hiddenOn = 0;
    for (const auto& t : on_)
        if (!has(chips_, t)) ++hiddenOn;
    const std::string addLabel = hiddenOn > 0 ? "+ Tag (+" + std::to_string(hiddenOn) + ")" : "+ Tag";
    centredText(cr, addLabel, {kSans, 7.0, 700, false, kInk}, addRect_, chips_.empty() ? Align::Left : Align::Right);
}

int TagRow::hit(Point p) const {
    for (size_t i = 0; i < chipRects_.size(); ++i)
        if (chipRects_[i].contains(p)) return static_cast<int>(i);
    return addRect_.contains(p) ? kAdd : -1;
}

std::vector<std::string> recentChips(Library& lib, const std::vector<std::string>& attached) {
    std::vector<std::string> out;
    const auto recent = lib.recentAnnotationTags();
    for (const auto& t : recent) {
        if (out.size() >= TagRow::kChips) break;
        if (has(attached, t)) out.push_back(t);
    }
    for (const auto& t : attached) {
        if (out.size() >= TagRow::kChips) break;
        if (!has(out, t)) out.push_back(t);
    }
    for (const auto& t : recent) {
        if (out.size() >= TagRow::kChips) break;
        if (!has(out, t)) out.push_back(t);
    }
    return out;
}

std::optional<std::vector<std::string>> setAnnotationTag(Nav& nav, const std::string& key, const std::string& tag, bool on) {
    auto now = nav.library().annotation(key);
    if (!now || now->deletedHere) return std::nullopt;
    AnnotationRecord a = *now;  // only the tags change, on the annotation as it is now
    if (on) nav.library().rememberAnnotationTag(tag);
    if (on == has(a.tags, tag)) return a.tags;
    if (on) a.tags.push_back(tag);
    else a.tags.erase(std::remove(a.tags.begin(), a.tags.end(), tag), a.tags.end());
    if (!nav.library().editAnnotation(a)) return std::nullopt;  // not the user's to change
    plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", a.key);
    return a.tags;
}

namespace {
TagPickerScreen::Tags allAnnotationTagCandidates(Library& lib) {
    // Order: recent annotation tags, local annotation tags (most used), synced Zotero /tags
    // directory (includes annotation-only tags from Zotero without pulling all annotations),
    // and local item tags.
    TagPickerScreen::Tags out;
    std::set<std::string> seen;
    const auto used = lib.annotationTags();
    auto countOf = [&](const std::string& t) -> int64_t {
        for (const auto& u : used)
            if (u.first == t) return u.second;
        return 0;
    };
    for (const auto& t : lib.recentAnnotationTags())
        if (seen.insert(t).second) out.emplace_back(t, countOf(t));
    for (const auto& u : used)
        if (seen.insert(u.first).second) out.push_back(u);
    for (const auto& t : lib.libraryTags())
        if (seen.insert(t.first).second) out.emplace_back(t.first, 0);
    for (const auto& t : lib.topTags(1 << 20))
        if (seen.insert(t.first).second) out.emplace_back(t.first, 0);
    return out;
}
}  // namespace

void pickAnnotationTag(Nav& nav, std::function<void(const std::string&)> chosen, bool reading) {
    TagPickerScreen::Options o;
    o.source = allAnnotationTagCandidates;
    o.placeholder = "Search or add a tag";
    o.note = "Put a tag on this highlight. Tags you use here come first.";
    o.unit = "note";
    o.addNew = true;
    o.reading = reading;
    nav.push(std::make_unique<TagPickerScreen>(std::move(chosen), std::move(o)));
}

void pickAnnotationTags(
    Nav& nav, std::vector<std::string> currentTags,
    std::function<std::optional<std::vector<std::string>>(const std::string& tag, bool on)> onToggle, bool reading) {
    TagPickerScreen::Options o;
    o.source = allAnnotationTagCandidates;
    o.placeholder = "Search or add a tag";
    o.note = "Tap tags to add or remove them. Tap Done when finished.";
    o.unit = "note";
    o.addNew = true;
    o.reading = reading;
    o.selected = std::move(currentTags);
    o.onToggle = std::move(onToggle);
    nav.push(std::make_unique<TagPickerScreen>(std::function<void(const std::string&)>{}, std::move(o)));
}

// ---- the bar ----------------------------------------------------------------------------------

const std::array<ZoteroColour, 8>& zoteroColours() {
    static const std::array<ZoteroColour, 8> colours = {{{"#ffd400", "Yellow"},
                                                         {"#ff6666", "Red"},
                                                         {"#5fb236", "Green"},
                                                         {"#2ea8e5", "Blue"},
                                                         {"#a28ae5", "Purple"},
                                                         {"#e56eee", "Magenta"},
                                                         {"#f19837", "Orange"},
                                                         {"#aaaaaa", "Gray"}}};
    return colours;
}

std::optional<uint32_t> noteMarkColour(const AnnotationRecord& a, bool color) {
    if (!color) return std::nullopt;
    return zoteroRgb(a.color);
}

std::string annotationAuthor(Library& lib, const AnnotationRecord& a) {
    if (a.lib == kMyLibrary || a.createdHere || a.authorName.empty()) return "";
    if (a.authorId != 0 && a.authorId == lib.userId()) return "";
    return a.authorName;
}

std::string annotationReadOnly(Library& lib, const AnnotationRecord& a) {
    if (lib.annotationEditable(a)) return "";
    const std::string author = annotationAuthor(lib, a);
    return author.empty() ? kReadOnlyGroup : "by " + author;
}

namespace {
const TextStyle kViewComment{kSerif, 8.5, 400};
}  // namespace

int AnnotationBar::cardWidth() const {
    const Rect page = ReaderScreen::pageArea();
    return std::min(page.w - 2 * kSide, kMaxCardW) + kShadowX;
}

void AnnotationBar::layoutComment() {
    commentTops_.clear();
    commentStarts_.clear();
    commentPage_ = 0;
    commentH_ = 0;
    if (comment_.empty()) return;
    const Rect page = ReaderScreen::pageArea();
    const int cardW = cardWidth() - kShadowX;
    if (mode_ == Mode::View) {
        commentH_ = measureText(comment_, kViewComment, cardW - 2 * kPad, 2).height;
        return;
    }
    if (mode_ != Mode::Edit) return;
    const int textW = std::max(100, cardW - 2 * kPad - kAccentW - kAccentGap);
    commentTops_ = lineTops(comment_, kEditComment, textW);
    const int lineH = commentTops_.size() > 1 ? commentTops_[1] : 46;
    // Cap inline comment height so the card never crowds out the highlight on small screens.
    const int maxRoom = std::max(lineH * 3, page.h / 4);
    commentStarts_.assign(1, 0);
    for (int i = 0; i + 1 < static_cast<int>(commentTops_.size()); ++i)
        if (commentTops_[i + 1] - commentTops_[commentStarts_.back()] > maxRoom) commentStarts_.push_back(i);
    commentH_ = std::min(commentTops_.back(), maxRoom);
}

int AnnotationBar::height() const {
    if (mode_ == Mode::Text) return kTextH;
    if (mode_ == Mode::View) return comment_.empty() ? kTextH : kViewLabelH + commentH_ + 44 + kShadowY;
    const int commentBlock = (mode_ == Mode::Edit && !comment_.empty()) ? (commentH_ + 8 + kCommentHintH + kCommentBottomGap) : 0;
    return kTopPad + commentBlock + kDotRowH + kDotTagGap + TagRow::kH + kTagBtnGap + kButtonH + kShadowY;
}

void AnnotationBar::setComment(std::string comment) {
    comment_ = std::move(comment);
    layoutComment();
    place(height());
}

bool AnnotationBar::turnCommentPage(int delta) {
    const int to = std::clamp(commentPage_ + delta, 0, commentPages() - 1);
    if (to == commentPage_) return false;
    commentPage_ = to;
    return true;
}

void AnnotationBar::setView(std::string label, std::string comment) {
    label_ = std::move(label);
    comment_ = std::move(comment);
    layoutComment();
    place(height());
}

AnnotationBar::AnnotationBar(Mode mode, Rect anchor, std::string colour, bool more, TagRow tags)
    : mode_(mode), anchor_(anchor), colour_(std::move(colour)), more_(more && (mode == Mode::Create || mode == Mode::Text)), tags_(std::move(tags)) {
    place(height());
}

void AnnotationBar::toggleTag(const std::string& tag) {
    std::vector<std::string> on = tags_.on();
    if (has(on, tag)) on.erase(std::remove(on.begin(), on.end(), tag), on.end());
    else on.push_back(tag);
    tags_.setOn(std::move(on));
}

void AnnotationBar::place(int h) {
    const Rect page = ReaderScreen::pageArea();
    const int w = cardWidth();
    const int cardW = w - kShadowX;
    // Centred horizontally over the anchor, clamped inside the page margins.
    const int x = std::clamp(anchor_.x + anchor_.w / 2 - cardW / 2, page.x + kSide,
                             std::max(page.x + kSide, page.x + page.w - kSide - w));
    // Above the selection, else below it; if neither has room (a tall selection or area), at the
    // page's edge on the side with more room, covering as little of it as can be.
    const int above = anchor_.y - kGap - (page.y + kGap), below = page.y + page.h - kGap - (anchor_.y + anchor_.h + kGap);
    int y = anchor_.y - h - kGap;
    if (h > above) y = h <= below || below > above ? anchor_.y + anchor_.h + kGap : page.y + kGap;
    if (y + h > page.y + page.h - kGap) y = page.y + page.h - kGap - h;  // never off the page
    if (y < page.y + kGap) y = page.y + kGap;
    rect_ = {x, y, w, h};
    const int commentBlock = (mode_ == Mode::Edit && !comment_.empty()) ? (commentH_ + 8 + kCommentHintH + kCommentBottomGap) : 0;
    commentRect_ = commentBlock > 0 ? Rect{rect_.x + kPad, rect_.y + kTopPad, cardW - 2 * kPad, commentBlock - kCommentBottomGap / 2} : Rect{};
    if (hasColours()) {
        const int tagY = rect_.y + kTopPad + commentBlock + kDotRowH + kDotTagGap;
        tags_.place({rect_.x + kPad, tagY, cardW - 2 * kPad, TagRow::kH});
    }
}

constexpr int kActionRowH = 92;

void AnnotationBar::showActions(std::vector<PluginAction> actions) {
    actions_ = std::move(actions);
    const int fit = (ReaderScreen::pageArea().h - 2 * kGap - 2 * kPad - kShadowY) / kActionRowH;
    if (static_cast<int>(actions_.size()) > fit) actions_.resize(static_cast<size_t>(std::max(fit, 0)));
    place(actions_.empty() ? height() : 2 * kPad + static_cast<int>(actions_.size()) * kActionRowH + kShadowY);
}

Rect AnnotationBar::actionRect(int i) const {
    return {rect_.x + kPad, rect_.y + kPad + i * kActionRowH, rect_.w - kShadowX - 2 * kPad, kActionRowH};
}

Rect AnnotationBar::dotRect(int i) const {
    if (!hasColours()) return {};
    const int cardW = rect_.w - kShadowX;
    const int commentBlock = (mode_ == Mode::Edit && !comment_.empty()) ? (commentH_ + 8 + kCommentHintH + kCommentBottomGap) : 0;
    const int w = (cardW - 2 * kPad) / 8;
    const int rem = (cardW - 2 * kPad) - w * 8;
    return {rect_.x + kPad + rem / 2 + i * w, rect_.y + kTopPad + commentBlock, w, kDotRowH};
}

Rect AnnotationBar::buttonRect(int i) const {
    const int n = buttons();
    if (i < 0 || i >= n) return {};
    const int cardW = rect_.w - kShadowX;
    const int cardH = rect_.h - kShadowY;
    const int colW = cardW / n;
    const int x = rect_.x + i * colW;
    const int w = (i + 1 == n) ? (rect_.x + cardW - x) : colW;
    const int bh = hasColours() ? kButtonH : cardH;
    const int y = hasColours() ? (rect_.y + cardH - kButtonH) : rect_.y;
    return {x, y, w, bh};
}

void AnnotationBar::draw(cairo_t* cr, bool color) const {
    drawCardFrame(cr, rect_);
    const Rect card{rect_.x, rect_.y, rect_.w - kShadowX, rect_.h - kShadowY};
    if (listing()) {  // More…: the plugins' actions, the plugin's name dimmed beside each
        const TextStyle title{kSans, 8, 500}, name{kSans, 7, 400, false, kSecondary};
        for (int i = 0; i < static_cast<int>(actions_.size()); ++i) {
            const Rect r = actionRect(i);
            const int nameW = std::min(measureText(actions_[i].pluginName, name, r.w / 2, 1).width + 10, r.w / 2);
            centredText(cr, actions_[i].title, title, {r.x + 20, r.y, r.w - nameW - 60, r.h}, Align::Left);
            centredText(cr, actions_[i].pluginName, name, {r.x + r.w - nameW - 20, r.y, nameW, r.h}, Align::Right);
            if (i + 1 < static_cast<int>(actions_.size())) hRule(cr, r.y + r.h - 1, r.x, r.x + r.w);
        }
        return;
    }
    if (mode_ == Mode::View) {  // "by Anna", and the comment: nothing here can be changed
        const int labelH = comment_.empty() ? card.h : kViewLabelH;
        centredText(cr, label_, {kSans, 8, 500, false, kSecondary},
                    {card.x + kPad, card.y + (comment_.empty() ? 0 : 8), card.w - 2 * kPad, labelH}, Align::Left);
        if (!comment_.empty())
            drawText(cr, comment_, kViewComment, {card.x + kPad, card.y + kViewLabelH, card.w - 2 * kPad, commentH_}, 2);
        return;
    }
    // Inline comment preview at top of Edit card (Direction 1: left-accented editorial block).
    if (mode_ == Mode::Edit && !comment_.empty()) {
        const int cy = card.y + kTopPad;
        const int textX = card.x + kPad + kAccentW + kAccentGap;
        const int textW = card.w - 2 * kPad - kAccentW - kAccentGap;
        // Left vertical accent bar in darkened highlight colour (or quiet dark gray on B&W).
        roundedRect(cr, card.x + kPad, cy + 4, kAccentW, std::max(28, commentH_ - 4), 3);
        if (color) {
            const uint32_t v = zoteroRgb(colour_);
            cairo_set_source_rgb(cr, ((v >> 16) & 0xff) * 0.78 / 255.0, ((v >> 8) & 0xff) * 0.78 / 255.0,
                                 (v & 0xff) * 0.78 / 255.0);
        } else {
            gray(cr, 75);
        }
        cairo_fill(cr);
        const int first = commentStarts_.empty() ? 0 : commentStarts_[static_cast<size_t>(commentPage_)];
        const int end = (commentPage_ + 1 < commentPages())
                            ? commentStarts_[static_cast<size_t>(commentPage_ + 1)]
                            : std::max(0, static_cast<int>(commentTops_.size()) - 1);
        drawTextLines(cr, comment_, kEditComment, {textX, cy, textW, commentH_}, first, std::max(1, end - first));
        const std::string hint = commentPages() > 1
                                     ? std::to_string(commentPage_ + 1) + " / " + std::to_string(commentPages()) + "  ·  Tap to edit"
                                     : "Tap to edit";
        centredText(cr, hint, {kSans, 5.8, 400, false, kTertiary},
                    {textX, cy + commentH_ + 4, textW, kCommentHintH}, Align::Right);
        hRule(cr, cy + commentH_ + 8 + kCommentHintH + kCommentBottomGap / 2, card.x + kPad, card.x + card.w - kPad, 228);
    }
    // Colour swatches with crisp gap ring and B&W-readable colour names underneath.
    for (int i = 0; i < (hasColours() ? 8 : 0); ++i) {
        const Rect d = dotRect(i);
        const auto& c = zoteroColours()[i];
        const bool chosen = colour_ == c.hex;
        const double cx = d.x + d.w / 2.0, cy = d.y + 30;
        const double r = 22.0;
        if (color) {
            const uint32_t v = zoteroRgb(c.hex);
            cairo_set_source_rgb(cr, (v >> 16) / 255.0, ((v >> 8) & 0xff) / 255.0, (v & 0xff) / 255.0);
        } else {
            gray(cr, shadeOf(c.hex));
        }
        cairo_arc(cr, cx, cy, r, 0, 2 * 3.14159265);
        cairo_fill_preserve(cr);
        gray(cr, 145);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);
        if (chosen) {  // crisp ring with clean white breathing gap
            gray(cr, kInk);
            cairo_set_line_width(cr, 3.5);
            cairo_arc(cr, cx, cy, r + 6.5, 0, 2 * 3.14159265);
            cairo_stroke(cr);
        }
        centredText(cr, c.name, {kSans, 5.8, chosen ? 700 : 400, false, chosen ? kInk : kSecondary},
                    {d.x, d.y + 62, d.w, 36});
    }
    if (hasColours()) {
        const Rect tr = tags_.rect();
        hRule(cr, tr.y - kDotTagGap / 2, card.x + kPad, card.x + card.w - kPad, 236);
        tags_.draw(cr);
    }
    // Bottom hairline-separated editorial action bar (zero nested boxes).
    const int n = buttons();
    if (n > 0) {
        const Rect b0 = buttonRect(0);
        if (hasColours()) hRule(cr, b0.y, card.x + 2, card.x + card.w - 2, 224);
        static const char* create[] = {"Highlight", "Underline", "Note", "More…"};
        static const char* text[] = {"Search", "More…"};
        for (int i = 0; i < n; ++i) {
            const Rect r = buttonRect(i);
            if (i > 0) fillRect(cr, {r.x, r.y + 18, 2, r.h - 36}, 230);
            const char* label = "";
            int iconKind = 0;  // 0 none, 1 note, 2 underline, 3 highlight, 4 trash, 5 search, 6 more
            if (mode_ == Mode::Create) {
                label = create[i];
                iconKind = i == 0 ? 3 : i == 1 ? 2 : i == 2 ? 1 : 6;
            } else if (mode_ == Mode::Edit) {
                const bool hasConv = !convertLabel_.empty();
                if (i == 0) {
                    label = comment_.empty() ? "Add note" : "Edit note";
                    iconKind = 1;
                } else if (hasConv && i == 1) {
                    label = convertLabel_.c_str();
                    iconKind = convertLabel_.find("highlight") != std::string::npos ? 3 : 2;
                } else {
                    label = "Delete";
                    iconKind = 4;
                }
            } else {
                label = text[i];
                iconKind = i == 0 ? 5 : 6;
            }
            const bool more = mode_ != Mode::Edit && i == n - 1 && more_;
            const std::string shown = more && working_ ? "Working…" : label;
            const int iconW = 26, gap = 10;
            const TextResult m = measureText(shown, kActionText, std::max(40, r.w - iconW - gap - 16), 1);
            const int totalW = iconW + gap + m.width;
            const int sx = r.x + std::max(8, (r.w - totalW) / 2);
            const double icy = r.y + r.h / 2.0;
            const double icx = sx + iconW / 2.0;
            switch (iconKind) {
                case 1: drawActionNoteIcon(cr, icx, icy, kInk); break;
                case 2: drawActionUnderlineIcon(cr, icx, icy, kInk); break;
                case 3: drawActionHighlightIcon(cr, icx, icy, kInk); break;
                case 4: drawActionTrashIcon(cr, icx, icy, kInk); break;
                case 5: drawActionSearchIcon(cr, icx, icy, kInk); break;
                case 6: drawActionMoreIcon(cr, icx, icy, kInk); break;
                default: break;
            }
            centredText(cr, shown, kActionText, {sx + iconW + gap, r.y, std::max(20, r.x + r.w - (sx + iconW + gap) - 8), r.h},
                        Align::Left);
        }
    }
}

AnnotationBar::Hit AnnotationBar::hit(Point p) const {
    if (listing()) {
        for (int i = 0; i < static_cast<int>(actions_.size()); ++i)
            if (actionRect(i).contains(p)) return {Action::Plugin, i};
        return {};
    }
    if (mode_ == Mode::Edit && !commentRect_.empty() && commentRect_.contains(p)) return {Action::Comment, -1};
    for (int i = 0; i < (hasColours() ? 8 : 0); ++i)
        if (dotRect(i).contains(p)) return {Action::Colour, i};
    if (const int t = hasColours() ? tags_.hit(p) : -1; t == TagRow::kAdd) return {Action::AddTag, -1};
    else if (t >= 0) return {Action::Tag, t};
    static const Action create[] = {Action::Highlight, Action::Underline, Action::Note, Action::More};
    static const Action text[] = {Action::Search, Action::More};
    for (int i = 0; i < buttons(); ++i)
        if (buttonRect(i).contains(p)) {
            if (mode_ == Mode::Create) return {create[i], -1};
            if (mode_ == Mode::Edit) {
                const bool hasConv = !convertLabel_.empty();
                return {i == 0 ? Action::Comment : (hasConv && i == 1) ? Action::Convert : Action::Delete, -1};
            }
            return {text[i], -1};
        }
    return {};
}

AnnotationEditor::AnnotationEditor(AnnotationRecord a, Rect anchor, std::vector<std::string> chips, std::string readOnly, Store store)
    : annotation_(std::move(a)),
      bar_(readOnly.empty() ? AnnotationBar::Mode::Edit : AnnotationBar::Mode::View, anchor, annotation_.color, false,
           readOnly.empty() ? TagRow(std::move(chips), annotation_.tags) : TagRow()),
      store_(std::move(store)),
      self_(std::make_shared<AnnotationEditor*>(this)) {
    if (!readOnly.empty()) {
        bar_.setView(std::move(readOnly), annotation_.type == "note" ? "" : annotation_.comment);
    } else {
        if (annotation_.type == "highlight") bar_.setConvertLabel("To underline");
        else if (annotation_.type == "underline") bar_.setConvertLabel("To highlight");
        if (annotation_.type != "note" && !annotation_.comment.empty()) bar_.setComment(annotation_.comment);
    }
}

AnnotationEditor::~AnnotationEditor() { *self_ = nullptr; }

// Just above the device's keyboard (on the PW5: {40, 690, 1156, 260}).
Rect AnnotationEditor::commentRect() {
    const int keyboard = profileFor(metrics().device, 300).keyboardHeightPx;
    const int top = keyboard > 0 ? metrics().height - keyboard : metrics().height / 2;
    return {40, top - 290, metrics().width - 80, 260};
}

Rect AnnotationEditor::commentRectAbove(Rect keyboard) {
    if (keyboard.empty()) return commentRect();
    return {40, std::max(0, keyboard.y - 290), metrics().width - 80, 260};
}
Rect AnnotationEditor::commentCancelRect(Rect box) { return {box.x + box.w - 30 - 150 - 16 - 160, box.y + 14, 160, 56}; }
Rect AnnotationEditor::commentSaveRect(Rect box) { return {box.x + box.w - 30 - 150, box.y + 14, 150, 56}; }

Rect AnnotationEditor::rect() const { return state_ == State::Comment ? commentBox_ : bar_.rect(); }

Rect AnnotationEditor::confirmRect(int i) const {
    const Rect r = bar_.rect();
    const Rect card{r.x, r.y, r.w - kShadowX, r.h - kShadowY};
    const int w = (card.w - 2 * kPad - kGap) / 2;
    const int y = card.y + card.h - kPad - kButtonH;
    return {card.x + kPad + i * (w + kGap), y, w, kButtonH};
}

std::string AnnotationEditor::question() const {
    if (annotation_.type == "note") return "Delete this note?";
    if (annotation_.type == "ink") return "Delete this handwriting?";
    if (annotation_.type == "underline") return "Delete this underline?";
    return annotation_.type == "image" ? "Delete this area?" : "Delete this highlight?";
}

void AnnotationEditor::editComment(Nav& nav) {
    if (readOnly()) return;  // the bar says why
    direct_ = true;
    enter(State::Comment, nav);
}

void AnnotationEditor::confirmDelete(Nav& nav) {
    if (readOnly()) return;
    direct_ = true;
    enter(State::Confirm, nav);
}

bool AnnotationEditor::takeChanged() {
    const bool c = changed_;
    changed_ = false;
    return c;
}

void AnnotationEditor::enter(State s, Nav& nav) {
    nav.damage(rect(), Waveform::Ui);
    if (s == State::Comment) {
        // From the comment as it is now: a sync may have brought one written on the computer.
        if (!store_.edit) {
            if (auto now = nav.library().annotation(annotation_.key); now && !now->deletedHere) annotation_ = *now;
        }
        commentField_.setText(annotation_.comment);
        base_ = annotation_.comment;
        nav.keyboard().show(KeyboardMode::Handwriting);
        commentBox_ = commentRectAbove(nav.keyboard().bounds());
    } else if (state_ == State::Comment) {
        nav.keyboard().hide();
    }
    state_ = s;
    nav.damage(rect(), Waveform::Ui);
}

void AnnotationEditor::draw(cairo_t* cr, bool color) const {
    if (state_ == State::Bar) return bar_.draw(cr, color);
    const Rect r = rect();
    if (state_ == State::Confirm) {
        drawCardFrame(cr, r);
        const Rect card{r.x, r.y, r.w - kShadowX, r.h - kShadowY};
        const Rect btn0 = confirmRect(0);
        centredText(cr, question(), {kSans, 9, 500}, {card.x + kPad, card.y + kTopPad, card.w - 2 * kPad, btn0.y - card.y - kTopPad - 12});
        drawButton(cr, btn0, "Delete", true);
        drawButton(cr, confirmRect(1), "Cancel", false);
        return;
    }
    roundedRect(cr, r.x + 1.5, r.y + 1.5, r.w - 3, r.h - 3, 18);
    gray(cr, 255);
    cairo_fill_preserve(cr);
    gray(cr, kInk);
    cairo_set_line_width(cr, 3);
    cairo_stroke(cr);
    drawText(cr, annotation_.type == "note" ? "Note" : "Comment", {kSans, 8, 500}, {r.x + 30, r.y + 24, r.w - 390, 50}, 1);
    drawButton(cr, commentCancelRect(r), "Cancel", false);
    drawButton(cr, commentSaveRect(r), "Save", true);
    const bool empty = commentField_.text().empty();
    const TextStyle style{kSerif, 9, 400, false, empty ? kTertiary : kInk};
    const Rect text{r.x + 30, r.y + 84, r.w - 60, 110};
    if (empty) drawText(cr, "Type a comment…", style, text, 2);
    else drawEditableMultiLine(cr, commentField_, style, text, 2, true);
    drawText(cr, "Return saves", {kSans, 6, 400, false, kTertiary}, {r.x + 30, r.y + r.h - 56, r.w - 60, 40}, 1, Align::Right);
}

AnnotationEditor::Result AnnotationEditor::onGesture(const Gesture& g, Nav& nav) {
    if (state_ == State::Comment) {
        if (g.type == GestureType::Tap) {
            if (commentCancelRect(commentBox_).contains(g.pos)) {
                nav.keyboard().hide();
                return Result::Closed;
            }
            if (commentSaveRect(commentBox_).contains(g.pos)) return saveComment(nav);
            if (!commentBox_.contains(g.pos)) return saveComment(nav);
        }
        const Rect text{commentBox_.x + 30, commentBox_.y + 84, commentBox_.w - 60, 110};
        const Rect hit{commentBox_.x + 16, commentBox_.y + 72, commentBox_.w - 32, commentBox_.h - 100};
        handleMultiLineEditGesture(commentField_, g, {kSerif, 9, 400, false, kInk}, text, 2, hit, commentBox_, nav);
        return Result::Open;
    }
    if (g.type == GestureType::Tap) return onTap(g.pos, nav);
    return Result::Open;
}

bool AnnotationEditor::onSwipe(Direction dir, Nav& nav) {
    if (state_ != State::Bar || bar_.commentPages() <= 1) return false;
    const int delta = (dir == Direction::Left || dir == Direction::Up)    ? 1
                    : (dir == Direction::Right || dir == Direction::Down) ? -1
                                                                          : 0;
    if (delta == 0) return false;
    if (bar_.turnCommentPage(delta)) nav.damage(bar_.rect(), Waveform::Ui);
    return true;
}

AnnotationEditor::Result AnnotationEditor::onTap(Point p, Nav& nav) {
    switch (state_) {
        case State::Comment: {
            Gesture tap{GestureType::Tap, p, p};
            return onGesture(tap, nav);
        }
        case State::Confirm:
            if (confirmRect(0).contains(p)) {
                if (store_.remove) {
                    store_.remove(annotation_.key);
                    changed_ = true;
                    return Result::Closed;
                }
                const bool told = nav.plugins().listening();
                const plugins::AnnotationRef ref = told ? plugins::annotationRef(nav.library(), annotation_) : plugins::AnnotationRef{};
                if (nav.library().deleteAnnotation(annotation_.key)) {
                    if (told) plugins::annotationDeleted(nav.plugins(), ref);
                    changed_ = true;
                }
                return Result::Closed;
            }
            if (confirmRect(1).contains(p)) {
                if (direct_) return Result::Closed;
                enter(State::Bar, nav);
            }
            return bar_.rect().contains(p) ? Result::Open : Result::Closed;
        case State::Bar:
            break;
    }
    if (!bar_.rect().contains(p)) return Result::Closed;
    if (readOnly()) return Result::Open;  // its line only
    const AnnotationBar::Hit hit = bar_.hit(p);
    if (hit.action == AnnotationBar::Action::Colour) {
        const std::string colour = zoteroColours()[hit.colour].hex;
        if (store_.edit) {
            if (colour != annotation_.color) {
                annotation_.color = colour;
                store_.edit(annotation_);
                changed_ = true;
            }
            bar_.setColour(colour);
            nav.damage(bar_.rect(), Waveform::Ui);
            return Result::Open;
        }
        // Change only the colour, on the annotation as it is now (a sync may have updated it).
        auto now = nav.library().annotation(annotation_.key);
        if (!now || now->deletedHere) return Result::Closed;
        annotation_ = *now;
        if (colour != annotation_.color) {
            annotation_.color = colour;
            if (!nav.library().editAnnotation(annotation_)) return Result::Closed;  // not the user's to change
            plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", annotation_.key);
            changed_ = true;
        }
        bar_.setColour(colour);
        nav.damage(bar_.rect(), Waveform::Ui);
    } else if (hit.action == AnnotationBar::Action::Tag) {
        const std::string tag = bar_.tags().chips()[static_cast<size_t>(hit.colour)];
        if (store_.edit) {
            auto& tags = annotation_.tags;
            const bool on = !bar_.tags().isOn(tag);
            if (on) {
                if (!has(tags, tag)) tags.push_back(tag);
            } else {
                tags.erase(std::remove(tags.begin(), tags.end(), tag), tags.end());
            }
            store_.edit(annotation_);
            changed_ = true;
            bar_.tags().setOn(tags);
            nav.damage(bar_.tags().rect(), Waveform::Ui);
            return Result::Open;
        }
        auto tags = setAnnotationTag(nav, annotation_.key, tag, !bar_.tags().isOn(tag));
        if (!tags) return Result::Closed;
        if (auto now = nav.library().annotation(annotation_.key)) annotation_ = *now;
        changed_ = changed_ || *tags != bar_.tags().on();
        bar_.tags().setOn(*tags);
        nav.damage(bar_.tags().rect(), Waveform::Ui);
    } else if (hit.action == AnnotationBar::Action::AddTag) {
        // The choice lands on the annotation even if this editor has gone meanwhile (a page turn).
        std::weak_ptr<AnnotationEditor*> self = self_;
        Nav* n = &nav;
        const std::string key = annotation_.key;
        if (store_.edit) {
            pickAnnotationTags(
                nav, annotation_.tags,
                [self, n](const std::string& tag, bool on) -> std::optional<std::vector<std::string>> {
                    auto alive = self.lock();
                    AnnotationEditor* e = alive ? *alive : nullptr;
                    if (!e) return std::nullopt;
                    auto& tags = e->annotation_.tags;
                    if (on) {
                        if (!has(tags, tag)) tags.push_back(tag);
                    } else {
                        tags.erase(std::remove(tags.begin(), tags.end(), tag), tags.end());
                    }
                    e->store_.edit(e->annotation_);
                    e->changed_ = true;
                    std::vector<std::string> chips;
                    if (on) chips.push_back(tag);
                    for (const auto& t : tags)
                        if (!has(chips, t) && chips.size() < TagRow::kChips) chips.push_back(t);
                    for (const auto& t : recentChips(n->library()))
                        if (!has(chips, t) && chips.size() < TagRow::kChips) chips.push_back(t);
                    e->bar_.tags().setChips(std::move(chips));
                    e->bar_.tags().setOn(tags);
                    return tags;
                });
            return Result::Open;
        }
        pickAnnotationTags(
            nav, annotation_.tags,
            [self, n, key](const std::string& tag, bool on) -> std::optional<std::vector<std::string>> {
                auto tags = setAnnotationTag(*n, key, tag, on);
                auto alive = self.lock();
                AnnotationEditor* e = alive ? *alive : nullptr;
                if (!e) {
                    if (tags) n->sync().pushSoon();
                    return tags;
                }
                if (!tags) return std::nullopt;
                if (auto now = n->library().annotation(key)) e->annotation_ = *now;
                e->changed_ = true;
                e->bar_.tags().setChips(recentChips(n->library(), *tags));
                e->bar_.tags().setOn(*tags);
                return tags;
            });
    } else if (hit.action == AnnotationBar::Action::Comment) {
        enter(State::Comment, nav);
    } else if (hit.action == AnnotationBar::Action::Convert) {
        const std::string nextType = annotation_.type == "underline" ? "highlight" : "underline";
        if (store_.edit) {
            annotation_.type = nextType;
            store_.edit(annotation_);
            changed_ = true;
            bar_.setConvertLabel(nextType == "highlight" ? "To underline" : "To highlight");
            nav.damage(bar_.rect(), Waveform::Ui);
            return Result::Open;
        }
        auto now = nav.library().annotation(annotation_.key);
        if (!now || now->deletedHere) return Result::Closed;
        annotation_ = *now;
        annotation_.type = nextType;
        if (!nav.library().editAnnotation(annotation_)) return Result::Closed;
        plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", annotation_.key);
        changed_ = true;
        bar_.setConvertLabel(nextType == "highlight" ? "To underline" : "To highlight");
        nav.damage(bar_.rect(), Waveform::Ui);
    } else if (hit.action == AnnotationBar::Action::Delete) {
        enter(State::Confirm, nav);
    }
    return Result::Open;
}

AnnotationEditor::Result AnnotationEditor::onKey(const KeyEvent& k, Nav& nav) {
    if (state_ != State::Comment) return Result::Open;
    if (k.code == KeyEvent::Code::Escape) {
        nav.keyboard().hide();
        return Result::Closed;
    }
    const bool wasEmpty = commentField_.text().empty();
    commentField_.apply(k);
    if (commentField_.submitted()) return saveComment(nav);
    const bool becameEmpty = !wasEmpty && commentField_.text().empty();
    nav.damage(commentBox_, becameEmpty ? Waveform::Ui : Waveform::Fast);
    return Result::Open;
}

AnnotationEditor::Result AnnotationEditor::saveComment(Nav& nav) {
    nav.keyboard().hide();
    const std::string& comment = commentField_.text();
    if (comment == base_) return Result::Closed;  // nothing typed: nothing to send
    if (store_.edit) {
        annotation_.comment = comment;
        store_.edit(annotation_);
        changed_ = true;
        return Result::Closed;
    }
    auto now = nav.library().annotation(annotation_.key);
    if (!now || now->deletedHere) return Result::Closed;
    annotation_ = *now;
    annotation_.comment = comment;
    if (!nav.library().editAnnotation(annotation_)) return Result::Closed;  // not the user's to change
    plugins::annotationEvent(nav.plugins(), nav.library(), "highlightChanged", annotation_.key);
    changed_ = true;
    return Result::Closed;
}

}  // namespace zk
