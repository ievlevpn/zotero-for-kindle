#include "screens/book_search.h"

#include "screens/reader.h"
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
constexpr int kHitH = 170;
Rect field() { return {kMargin + 70, 30, W() - 2 * kMargin - 70, 92}; }
Rect clearFieldRect() {
    const Rect f = field();
    return {f.x + f.w - 88, f.y, 88, f.h};
}
}  // namespace

BookSearchScreen::BookSearchScreen(ReaderScreen& r, std::string query)
    : reader_(r), keyboardShown_(query.empty()), pending_(std::move(query)) {
    reader_.setSearchListener([this](uint64_t id, const std::vector<SearchHit>& hits) {
        if (id != requestId_) return;
        hits_ = hits;
        searching_ = false;
        gotResults_ = true;
    });
}

BookSearchScreen::~BookSearchScreen() { reader_.setSearchListener(nullptr); }

std::string BookSearchScreen::emptyMessage() const {
    if (!searched_ || !hits_.empty()) return "";
    return reader_.webPage() ? "Not found on this page." : "Not found in this book.";
}

void BookSearchScreen::updatePager() {
    const int avail = std::max(kHitH, areaBottom_ - kHeaderH - kPageIndicatorH);
    const int perPage = std::max(1, avail / kHitH);
    pager_ = Pager(static_cast<int64_t>(hits_.size()), perPage);
}

void BookSearchScreen::onShow(Nav& nav) {
    if (!pending_.empty()) {  // the selection's words: their hits, the whole screen for them
        field_.setText(std::move(pending_));
        pending_.clear();
        keyboardShown_ = false;
        areaBottom_ = H();
        run(nav);
        return;
    }
    keyboardShown_ = true;
    nav.keyboard().show(KeyboardMode::Handwriting);
    const Rect kb = nav.keyboard().bounds();
    areaBottom_ = kb.empty() ? H() : kb.y;
    updatePager();
}

void BookSearchScreen::run(Nav& nav) {
    if (field_.text().empty() || !reader_.worker()) return;
    searching_ = true;
    searched_ = true;
    hits_.clear();
    updatePager();
    requestId_ = reader_.worker()->search(field_.text());
    nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
}

void BookSearchScreen::onTick(Nav& nav) {
    reader_.pumpEvents(nav, false);  // results arrive through the reader's worker
    if (gotResults_) {
        gotResults_ = false;
        updatePager();
        nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
    }
}

std::vector<Rect> BookSearchScreen::hitRects() const {
    std::vector<Rect> out;
    const int64_t off = pager_.offset();
    const int64_t end = std::min<int64_t>(hits_.size(), off + pager_.perPage());
    for (int64_t i = off; i < end; ++i) {
        const int y = kHeaderH + static_cast<int>(i - off) * kHitH;
        if (y + kHitH > areaBottom_) break;
        out.push_back({kMargin, y, W() - 2 * kMargin, kHitH});
    }
    return out;
}

void BookSearchScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    fillRect(cr, {0, 0, W(), H()}, 255);
    drawHeader(cr, "", true);
    gray(cr, kInk);
    cairo_set_line_width(cr, 3);
    roundedRect(cr, field().x + 1.5, field().y + 1.5, field().w - 3, field().h - 3, field().h / 2.0);
    cairo_stroke(cr);
    searchIcon(cr, field().x + 54, field().y + field().h / 2.0 - 4, kTertiary);
    const bool empty = field_.text().empty();
    const int rightPad = empty ? 24 : 88;
    const Rect textBox{field().x + 96, field().y, field().w - 96 - rightPad, field().h};
    if (empty) {
        centredText(cr, reader_.webPage() ? "Search in this page…" : "Search in this book…",
                    {kSans, 9, 400, false, kTertiary}, textBox, Align::Left);
    } else {
        drawEditableSingleLine(cr, field_, {kSans, 9, 400, false, kInk}, textBox, keyboardShown_);
    }
    if (!empty && !keyboardShown_) centredText(cr, "×", {kSans, 11, 500, false, kSecondary}, clearFieldRect());
    if (searching_) {
        drawText(cr, "Searching…", {kSerif, 10, 400, false, kSecondary}, {kMargin, kHeaderH + 120, W() - 2 * kMargin, 80}, 1,
                 Align::Center);
        return;
    }
    if (!emptyMessage().empty()) {
        drawText(cr, emptyMessage(), {kSerif, 10, 400, false, kSecondary}, {kMargin, kHeaderH + 120, W() - 2 * kMargin, 80}, 1,
                 Align::Center);
        return;
    }
    if (!searched_) {
        drawText(cr, "Press Return to search.", {kSerif, 9, 400, false, kTertiary}, {kMargin, kHeaderH + 120, W() - 2 * kMargin, 80}, 1,
                 Align::Center);
        return;
    }
    auto rects = hitRects();
    const size_t off = static_cast<size_t>(pager_.offset());
    for (size_t i = 0; i < rects.size(); ++i) {
        const Rect r = rects[i];
        const SearchHit& h = hits_[off + i];
        drawText(cr, "p. " + std::to_string(reader_.shownPage(h.page)), {kSans, 7, 500, false, kSecondary}, {r.x, r.y + 18, 200, 40}, 1);
        drawText(cr, h.snippet, {kSerif, 8.5, 400}, {r.x, r.y + 60, r.w, r.h - 70}, 2);
        hRule(cr, r.y + r.h - 2, r.x, r.x + r.w);
    }
    if (pager_.pages() > 1)
        drawPageIndicator(cr, {0, areaBottom_ - kPageIndicatorH, W(), kPageIndicatorH}, pager_.page(), pager_.pages());
}

void BookSearchScreen::leave(Nav& nav) {
    keyboardShown_ = false;
    nav.keyboard().hide();
    nav.pop();
}

void BookSearchScreen::onKey(const KeyEvent& k, Nav& nav) {
    if (k.code == KeyEvent::Code::Escape) {
        leave(nav);
        return;
    }
    const bool wasEmpty = field_.text().empty();
    field_.apply(k);
    if (k.code == KeyEvent::Code::Return && !field_.text().empty() && reader_.worker()) return run(nav);
    const bool becameEmpty = !wasEmpty && field_.text().empty();
    nav.damage(field(), becameEmpty ? Waveform::Ui : Waveform::Fast);
}

bool BookSearchScreen::dragsAtOnceFrom(Point at) const {
    return field().contains(at) && (field_.text().empty() || !clearFieldRect().contains(at));
}

void BookSearchScreen::onGesture(const Gesture& g, Nav& nav) {
    if (g.type == GestureType::Swipe && !hits_.empty()) {
        const bool moved = g.dir == Direction::Up ? pager_.next() : g.dir == Direction::Down && pager_.prev();
        if (moved) nav.damage({0, kHeaderH, W(), areaBottom_ - kHeaderH}, Waveform::Quality);
        return;
    }
    const Rect f = field();
    const int rightPad = field_.text().empty() ? 24 : 88;
    const Rect textBox{f.x + 96, f.y, f.w - 96 - rightPad, f.h};
    const Rect editHit{f.x, f.y, f.w - (field_.text().empty() ? 0 : 88), f.h};
    if ((g.type == GestureType::DragStart || g.type == GestureType::DragMove || g.type == GestureType::DragEnd) &&
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, editHit, f, nav)) {
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (headerBackRect().contains(g.pos) && !f.contains(g.pos)) {
        leave(nav);
        return;
    }
    if (!field_.text().empty() && clearFieldRect().contains(g.pos)) {
        field_.setText("");
        hits_.clear();
        searched_ = false;
        searching_ = false;
        updatePager();
        keyboardShown_ = true;
        nav.keyboard().show(KeyboardMode::Handwriting);
        const Rect kb = nav.keyboard().bounds();
        areaBottom_ = kb.empty() ? H() : kb.y;
        nav.damage({0, 0, W(), H()}, Waveform::Quality);
        return;
    }
    if (f.contains(g.pos)) {
        keyboardShown_ = true;
        nav.keyboard().show(KeyboardMode::Handwriting);
        const Rect kb = nav.keyboard().bounds();
        const int nextBottom = kb.empty() ? H() : kb.y;
        handleSingleLineEditGesture(field_, g, {kSans, 9, 400, false, kInk}, textBox, f, f, nav);
        if (nextBottom != areaBottom_) {  // opened without it (a selection's Search): hits above it now
            areaBottom_ = nextBottom;
            updatePager();
            nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
        } else if (field_.text().empty()) {
            nav.damage(f, Waveform::Fast);
        }
        return;
    }
    auto rects = hitRects();
    const size_t off = static_cast<size_t>(pager_.offset());
    for (size_t i = 0; i < rects.size(); ++i)
        if (rects[i].contains(g.pos)) {
            const SearchHit hit = hits_[off + i];
            ReaderScreen& r = reader_;
            leave(nav);
            r.jumpToHit(hit);
            return;
        }
}

}  // namespace zk
