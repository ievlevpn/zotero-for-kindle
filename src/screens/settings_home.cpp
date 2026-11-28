#include "screens/settings_home.h"

#include <algorithm>

#include "app/settings_store.h"
#include "screens/plugin_entries.h"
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
constexpr int kOptionH = 130, kNoteH = 110;
const TextStyle kOption{kSans, 9, 500}, kNote{kSans, 7.5, 400, false, kSecondary};

}  // namespace

int HomeChoices::chosen() const {
    for (size_t i = 0; i < options.size(); ++i)
        if (options[i].value == stored) return static_cast<int>(i);
    return -1;
}

std::string HomeChoices::line() const {
    const int i = chosen();
    return i >= 0 ? options[static_cast<size_t>(i)].label : unavailable;
}

HomeChoices homeChoices(Nav& nav, PluginHost* host) {
    HomeChoices c;
    c.options.push_back({"", "Built-in"});
    if (PluginEntries* e = nav.pluginEntries())
        for (const auto& s : e->homeScreens()) c.options.push_back({s.pluginId + "/" + s.screenId, s.title + " — " + s.pluginName});
    c.stored = loadSettings(nav.library(), nav.device()).homeScreen;
    if (c.chosen() < 0) {
        const std::string id = c.stored.substr(0, c.stored.find('/'));
        std::string name = id;
        if (host)
            for (const auto& s : host->status())
                if (s.folder.dir == id) name = pluginName(s);
        c.unavailable = name + " — not available";
    }
    return c;
}

HomeSettingScreen::HomeSettingScreen(PluginHostFn plugins) : plugins_(std::move(plugins)) {}

int HomeSettingScreen::perPage() const {
    const int top = kHeaderH + 20;
    const int extra = (!choices_.unavailable.empty() ? kNoteH + 20 : 0) + kPageIndicatorH;
    return std::max(1, (H() - top - extra - 20) / kOptionH);
}

void HomeSettingScreen::load(Nav& nav) {
    PluginEntries* e = nav.pluginEntries();
    version_ = e ? std::optional<uint64_t>(e->version()) : std::nullopt;
    choices_ = homeChoices(nav, plugins_ ? plugins_() : nullptr);
    const int page = pager_.page();
    pager_ = Pager(static_cast<int64_t>(choices_.options.size()), perPage());
    while (pager_.page() < page && pager_.next()) {
    }
}

void HomeSettingScreen::onShow(Nav& nav) { load(nav); }

void HomeSettingScreen::onTick(Nav& nav) {
    PluginEntries* e = nav.pluginEntries();
    if (!e || version_ == e->version()) return;
    load(nav);
    nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Ui);
}

std::vector<Rect> HomeSettingScreen::optionRects() const {
    const int top = kHeaderH + 20;
    const int64_t off = pager_.offset();
    const int n = static_cast<int>(std::min<int64_t>(pager_.perPage(), static_cast<int64_t>(choices_.options.size()) - off));
    std::vector<Rect> out;
    for (int i = 0; i < n; ++i) out.push_back({kMargin, top + i * kOptionH, W() - 2 * kMargin, kOptionH});
    return out;
}

Rect HomeSettingScreen::noteRect() const {
    const auto rects = optionRects();
    const int y = rects.empty() ? kHeaderH + 40 : rects.back().y + rects.back().h + 20;
    return {kMargin, y, W() - 2 * kMargin, kNoteH};
}

void HomeSettingScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    fillRect(cr, {0, 0, W(), H()}, 255);
    drawHeader(cr, "Home", true);
    const auto rects = optionRects();
    const int chosen = choices_.chosen();
    const size_t off = static_cast<size_t>(pager_.offset());
    for (size_t i = 0; i < rects.size(); ++i) {
        const Rect& r = rects[i];
        const size_t idx = off + i;
        if (i > 0) hRule(cr, r.y, r.x, r.x + r.w);
        centredText(cr, choices_.options[idx].label, kOption, {r.x, r.y, r.w - 100, r.h}, Align::Left);
        if (static_cast<int>(idx) == chosen) checkIcon(cr, r.x + r.w - 26, r.y + r.h / 2.0, kInk);
    }
    if (!choices_.unavailable.empty())
        drawText(cr, choices_.unavailable + " (showing Built-in)", kNote, noteRect(), 2);
    if (pager_.pages() > 1)
        drawPageIndicator(cr, {0, H() - kPageIndicatorH, W(), kPageIndicatorH}, pager_.page(), pager_.pages());
}

void HomeSettingScreen::onGesture(const Gesture& g, Nav& nav) {
    if (g.type == GestureType::Swipe && (g.dir == Direction::Up ? pager_.next() : g.dir == Direction::Down && pager_.prev())) {
        nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (headerBackRect().contains(g.pos)) {
        nav.pop();
        return;
    }
    const auto rects = optionRects();
    const size_t off = static_cast<size_t>(pager_.offset());
    for (size_t i = 0; i < rects.size(); ++i) {
        const size_t idx = off + i;
        if (!rects[i].contains(g.pos) || static_cast<int>(idx) == choices_.chosen()) continue;
        AppSettings s = loadSettings(nav.library(), nav.device());
        s.homeScreen = choices_.options[idx].value;
        saveSettings(nav.library(), nav.device(), s);
        load(nav);  // the stored choice is offered now: no note
        nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Ui);
        return;
    }
}

}  // namespace zk
