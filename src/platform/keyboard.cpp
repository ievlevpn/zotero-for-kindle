#include "platform/keyboard.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string_view>

#include "core/wake.h"

namespace zk {

namespace {

constexpr int kMaxImeDelete = 10'000;

bool parseNonNegativeInt(std::string_view s, int& out) {
    if (s.empty()) return false;
    long long v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
        if (v > kMaxImeDelete) v = kMaxImeDelete;
    }
    out = static_cast<int>(v);
    return true;
}

bool isBareNewline(std::string_view s) { return s == "\n" || s == "\r" || s == "\r\n"; }

class LipcKeyboard final : public Keyboard {
public:
    LipcKeyboard(Lipc& lipc, std::unique_ptr<HwrReceiver> hwr) : lipc_(lipc), hwr_(std::move(hwr)) {
        if (hwr_) {
            hwrReady_ = hwr_->start([this](const std::string& prop, const std::string& val) { onProperty(prop, val); });
            if (!hwrReady_) hwr_.reset();
        }
    }

    ~LipcKeyboard() override {
        hide();
        if (hwr_) hwr_->stop();
    }

    void show() override { show(KeyboardMode::Plain); }

    void show(KeyboardMode mode) override {
        const bool wantHwr = mode == KeyboardMode::Handwriting && hwrReady_;
        if (shown_ && shownHwr_ == wantHwr) return;
        if (shown_) hide();
        {
            std::lock_guard<std::mutex> lock(mu_);
            queue_.clear();
        }
        // The argument names our window's ID from its title (S3).
        lipc_.set("com.lab126.keyboard", "open", keyboardOpenArg(mode, hwrReady_));
        {
            std::lock_guard<std::mutex> lock(mu_);
            shown_ = true;
            shownHwr_ = wantHwr;
        }
        // Store the raw screen-space LIPC bounds string so bounds() always projects against the
        // live window origin.y and metrics().scale (surviving fullscreen exit & scale/rotation changes).
        rawBounds_ = lipc_.get("com.lab126.keyboard", "bounds");
    }

    void hide() override {
        if (!shown_) return;
        {
            std::lock_guard<std::mutex> lock(mu_);
            shown_ = false;
            shownHwr_ = false;
            queue_.clear();
        }
        rawBounds_.clear();
        lipc_.set("com.lab126.keyboard", "close", "org.zotero.kindle");  // an empty argument is ignored (S3)
    }

    Rect bounds() const override {
        if (!shown_) return {};
        const Metrics m = metrics();
        Rect b = parseKeyboardBounds(rawBounds_, m.origin.y, m.scale);
        if (b.w == 0) b = keyboardFallback(m, profileFor(m.device, m.ppi));
        return b;
    }
    bool supportsHandwriting() const override { return hwrReady_; }
    bool handwritingActive() const override { return shown_ && shownHwr_; }

    void pollEvents(std::vector<KeyEvent>& out) override {
        if (hwr_ && hwrReady_ && shown_ && shownHwr_) hwr_->poll();
        std::lock_guard<std::mutex> lock(mu_);
        if (queue_.empty()) return;
        out.insert(out.end(), std::make_move_iterator(queue_.begin()), std::make_move_iterator(queue_.end()));
        queue_.clear();
    }

    bool hasPendingEvents() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return !queue_.empty();
    }

private:
    void onProperty(const std::string& property, const std::string& value) {
        auto ev = parseKeyboardProperty(property, value);
        if (!ev) return;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!shown_ || !shownHwr_) return;
            queue_.push_back(std::move(*ev));
        }
        wakeUi();
    }

    Lipc& lipc_;
    std::unique_ptr<HwrReceiver> hwr_;
    bool hwrReady_ = false;
    bool shown_ = false;
    bool shownHwr_ = false;
    std::string rawBounds_;
    mutable std::mutex mu_;
    std::vector<KeyEvent> queue_;
};

}  // namespace

std::unique_ptr<Keyboard> makeLipcKeyboard(Lipc& lipc, std::unique_ptr<HwrReceiver> hwr) {
    return std::make_unique<LipcKeyboard>(lipc, std::move(hwr));
}

std::string keyboardOpenArg(KeyboardMode mode, bool hwrAvailable) {
    return mode == KeyboardMode::Handwriting && hwrAvailable ? "org.zotero.kindle:abc:1" : "org.zotero.kindle:abc:0";
}

std::optional<KeyEvent> parseKeyboardCommit(const std::string& value) {
    if (value.empty()) return std::nullopt;
    if (isBareNewline(value)) return KeyEvent{KeyEvent::Code::Return, ""};
    return KeyEvent{KeyEvent::Code::Text, value};
}

std::optional<KeyEvent> parseKeyboardDelete(const std::string& value) {
    if (value.empty()) return std::nullopt;
    const std::string_view sv(value);
    const size_t colon = sv.find(':');
    int before = 0;
    if (colon == std::string_view::npos) {
        if (!parseNonNegativeInt(sv, before)) return std::nullopt;
    } else {
        int after = 0;
        if (!parseNonNegativeInt(sv.substr(0, colon), before)) return std::nullopt;
        if (!parseNonNegativeInt(sv.substr(colon + 1), after)) return std::nullopt;
    }
    if (before <= 0) return std::nullopt;
    return KeyEvent{KeyEvent::Code::Backspace, "", before};
}

std::optional<KeyEvent> parseKeyboardReplace(const std::string& value) {
    const std::string_view sv(value);
    const size_t c1 = sv.find(':');
    if (c1 == std::string_view::npos) return std::nullopt;
    const size_t c2 = sv.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return std::nullopt;
    int before = 0, after = 0;
    if (!parseNonNegativeInt(sv.substr(0, c1), before)) return std::nullopt;
    if (!parseNonNegativeInt(sv.substr(c1 + 1, c2 - c1 - 1), after)) return std::nullopt;
    std::string text(sv.substr(c2 + 1));
    if (before == 0 && text.empty()) return std::nullopt;
    if (before == 0 && isBareNewline(text)) return KeyEvent{KeyEvent::Code::Return, ""};
    return KeyEvent{KeyEvent::Code::Replace, std::move(text), before};
}

std::optional<KeyEvent> parseKeyboardProperty(const std::string& property, const std::string& value) {
    if (property == "keyboardCommit") return parseKeyboardCommit(value);
    if (property == "keyboardDelete") return parseKeyboardDelete(value);
    if (property == "keyboardReplace") return parseKeyboardReplace(value);
    if (property == "keyboardSetPreeditString") return std::nullopt;  // composition preview: accepted no-op
    return std::nullopt;
}

Rect parseKeyboardBounds(const std::string& v, int windowTop, double scale) {
    int x = 0, y = 0, w = 0, h = 0;
    if (std::sscanf(v.c_str(), "%d:%d:%d:%d", &x, &y, &w, &h) != 4 || w <= 0 || h <= 0) return {};
    auto app = [scale](int px) { return static_cast<int>(std::lround(px / scale)); };  // ScaledDisplay
    return {app(x), app(y - windowTop), app(w), app(h)};
}

Rect keyboardFallback(const Metrics& m, const DeviceProfile& p) {
    // p.keyboardHeightPx is in unscaled 300-ppi window pixels; scale down by any active UI scale.
    const double baseScale = (m.ppi > 0 && m.ppi < 300) ? static_cast<double>(m.ppi) / 300.0 : 1.0;
    const double uiScale = m.scale > 0 ? std::max(1.0, m.scale / baseScale) : 1.0;
    const int h = p.keyboardHeightPx > 0 ? static_cast<int>(std::lround(p.keyboardHeightPx / uiScale)) : m.height - m.height / 2;
    return {0, m.height - h, m.width, h};
}

}  // namespace zk
