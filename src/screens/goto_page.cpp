#include "screens/goto_page.h"

#include <cmath>
#include <cstdlib>

#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }
const char* const kKeys[4][3] = {{"1", "2", "3"}, {"4", "5", "6"}, {"7", "8", "9"}, {"%", "0", "⌫"}};
constexpr int kKeyW = 300, kGap = 24;

struct PadLayout {
    int left = 0, width = 0, fieldY = 0, fieldH = 0, padY = 0, keyH = 0, goH = 0, gap = kGap;
};

PadLayout padLayout() {
    PadLayout l;
    l.width = 3 * kKeyW + 2 * kGap;
    l.left = (W() - l.width) / 2;
    // Standard portrait layout fits comfortably on >= 1270 px; compact vertically in landscape.
    constexpr int kDefaultFieldY = kHeaderH + 40;
    constexpr int kDefaultPadY = kDefaultFieldY + 260;
    constexpr int kDefaultKeyH = 150, kDefaultGoH = 110;
    if (kDefaultPadY + 4 * (kDefaultKeyH + kGap) + kDefaultGoH + 20 <= H()) {
        l.fieldY = kDefaultFieldY;
        l.fieldH = 120;
        l.padY = kDefaultPadY;
        l.keyH = kDefaultKeyH;
        l.goH = kDefaultGoH;
        l.gap = kGap;
        return l;
    }
    l.gap = 16;
    l.fieldY = kHeaderH + 16;
    l.fieldH = 96;
    l.padY = l.fieldY + l.fieldH + 64;
    const int avail = std::max(300, H() - l.padY - 20);
    l.goH = std::clamp(avail / 6, 76, 100);
    l.keyH = std::max(64, (avail - l.goH - 4 * l.gap) / 4);
    return l;
}

}  // namespace

GoToPageScreen::GoToPageScreen(int pageCount, int currentPage, std::function<void(int)> go, bool reading,
                               std::string title, bool allowPercent)
    : pageCount_(pageCount), current_(currentPage), go_(std::move(go)), reading_(reading),
      title_(title.empty() ? "Go to" : std::move(title)), allowPercent_(allowPercent) {}

Rect GoToPageScreen::keyRect(const std::string& key) {
    const PadLayout l = padLayout();
    if (key == "Go") return {l.left, l.padY + 4 * (l.keyH + l.gap), l.width, l.goH};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 3; ++c)
            if (key == kKeys[r][c]) return {l.left + c * (kKeyW + kGap), l.padY + r * (l.keyH + l.gap), kKeyW, l.keyH};
    return {};
}

void GoToPageScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    fillRect(cr, {0, 0, W(), metrics().height}, 255);
    drawHeader(cr, title_, true);
    const PadLayout l = padLayout();
    // The field.
    const Rect field{l.left, l.fieldY, l.width, l.fieldH};
    roundedRect(cr, field.x + 1.5, field.y + 1.5, field.w - 3, field.h - 3, 12);
    gray(cr, kInk);
    cairo_set_line_width(cr, 3);
    cairo_stroke(cr);
    const bool empty = entry_.empty();
    centredText(cr, empty ? "Page " + std::to_string(current_ + 1) : entry_,
                {kSans, 13, empty ? 400 : 700, false, empty ? kTertiary : kInk},
                {field.x + 30, field.y, field.w - 60, field.h}, Align::Left);
    const std::string hint = allowPercent_ ? ("1–" + std::to_string(pageCount_) + ", or a percentage")
                                           : ("Enter page number 1–" + std::to_string(pageCount_));
    drawText(cr, error_.empty() ? hint : error_,
             {kSans, 7.5, error_.empty() ? 400 : 700, false, error_.empty() ? kSecondary : kInk},
             {l.left, field.y + field.h + 16, l.width, 50}, 1);
    for (const auto& row : kKeys)
        for (const char* k : row) {
            if (!allowPercent_ && std::string(k) == "%") continue;
            drawButton(cr, keyRect(k), k, false);
        }
    drawButton(cr, keyRect("Go"), "Go", true);
}

void GoToPageScreen::onGesture(const Gesture& g, Nav& nav) {
    if (g.type != GestureType::Tap) return;
    if (headerBackRect().contains(g.pos)) {
        nav.pop();
        return;
    }
    for (const char* k : {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "%", "⌫", "Go"}) {
        if (!allowPercent_ && std::string(k) == "%") continue;
        if (keyRect(k).contains(g.pos)) return press(k, nav);
    }
}

void GoToPageScreen::press(const std::string& key, Nav& nav) {
    error_.clear();
    const bool percent = !entry_.empty() && entry_.back() == '%';
    if (key == "⌫") {
        if (!entry_.empty()) entry_.pop_back();
    } else if (key == "%") {
        if (!entry_.empty() && !percent) entry_ += "%";
    } else if (key == "Go") {
        if (entry_.empty()) return;
        const long n = std::strtol(entry_.c_str(), nullptr, 10);
        int page = -1;
        if (percent) {
            if (n <= 100) page = static_cast<int>(std::lround(n / 100.0 * std::max(0, pageCount_ - 1)));
            else error_ = "Up to 100%.";
        } else if (n >= 1 && n <= pageCount_) {
            page = static_cast<int>(n) - 1;
        } else {
            error_ = "There are " + std::to_string(pageCount_) + " pages.";
        }
        if (page >= 0) {
            nav.pop();
            if (go_) go_(page);
            return;
        }
    } else if (!percent && entry_.size() < 6) {
        entry_ += key;
    }
    const PadLayout l = padLayout();
    nav.damage({0, l.fieldY, W(), l.padY - l.fieldY}, Waveform::Fast);
}

}  // namespace zk
