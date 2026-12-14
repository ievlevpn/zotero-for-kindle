#include "app/app.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>

#include "app/session.h"
#include "core/log.h"
#include "ui/metrics.h"
#include "store/db.h"
#include "ui/widgets.h"

namespace zk {

namespace {

int64_t steadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

const std::vector<std::string> kTabNames = {"Home", "Library", "Collections", "Notes"};

}  // namespace

App::App(Display& display, Library& lib, SyncControl& sync, Keyboard& keyboard, std::function<int64_t()> clock)
    : display_(display), lib_(lib), sync_(&sync), keyboard_(keyboard), clock_(clock ? std::move(clock) : steadyMs),
      canvas_(display.width(), display.height()), baseScale_(metrics().scale) {}

App::~App() { closeAll(); }

void App::closeAll() {
    while (!graveyard_.empty()) graveyard_.pop_back();
    lastVisible_ = nullptr;
    if (lock_) {
        close(*lock_);
        lock_.reset();
    }
    for (int t = 0; t < kTabs; ++t) {
        const int tab = (tab_ + t) % kTabs;  // the visible tab first
        while (!stacks_[tab].empty()) {
            close(*stacks_[tab].back());
            stacks_[tab].pop_back();
        }
    }
}

void App::close(Screen& s) {
    screenSizes_.erase(s.serial());
    caller_ = &s;
    guard([&] { s.onClose(*this); });
    caller_ = nullptr;
}

void App::retire(std::unique_ptr<Screen> s) {
    close(*s);
    graveyard_.push_back(std::move(s));
}

Library& App::library() { return session_ ? session_->library() : lib_; }

SyncControl& App::sync() {
    if (session_)
        if (SyncService* s = session_->sync()) return *s;
    return *sync_;
}

void App::setRoot(int tab, std::unique_ptr<Screen> s) {
    stacks_[tab].clear();
    stacks_[tab].push_back(std::move(s));
}

Screen* App::visibleTop() const {
    if (lock_) return lock_.get();
    return stacks_[tab_].empty() ? nullptr : stacks_[tab_].back().get();
}

void App::lock(std::unique_ptr<Screen> s) {
    if (!s) return;
    if (lock_) retire(std::move(lock_));
    lock_ = std::move(s);
    if (questionShown_) {  // shown again once unlocked
        questionShown_ = false;
        shownSince_ = -1;
    }
    showTop();
    pending_.push_back({{0, 0, logicalW(), logicalH()}, Waveform::Full});
}

void App::unlock() {
    if (!lock_) return;
    retire(std::move(lock_));
    showTop();
    pending_.push_back({{0, 0, logicalW(), logicalH()}, Waveform::Full});
}

namespace {

}  // namespace

void App::toast(const std::string& text) {
    toast_ = text;
    lastToast_ = text;
    toastUntil_ = clock_() + 3000;
    pending_.push_back({toastRect(), Waveform::Ui});
}

void App::confirm(uint64_t id, PluginConfirm view, std::function<void(bool)> answered) {
    questions_.push_back({id, std::move(view), std::move(answered), -1});
}

void App::withdrawConfirm(uint64_t id) {
    for (auto it = questions_.begin(); it != questions_.end(); ++it) {
        if (it->id != id) continue;
        if (it == questions_.begin() && questionShown_) {
            pending_.push_back({it->view.rect(), Waveform::Quality});  // what was under it, without ghosts
            questionShown_ = false;
            shownSince_ = -1;
        }
        questions_.erase(it);
        return;
    }
}

const PluginConfirm* App::confirmShown() const {
    return questionShown_ && !questions_.empty() ? &questions_.front().view : nullptr;
}

void App::showQuestion() {
    if (questionShown_ || answeredThisStep_ || questions_.empty() || background_ || lock_ || !visibleTop()) return;
    Question& q = questions_.front();
    const int64_t now = clock_();
    // Never over a page turn or a pen on the glass: once it has landed or lifted (or seems stuck).
    const bool penOnGlass = penDown_ && now - penLastMs_ < kPenDownStaleMs;
    if (visibleTop()->midTurn() || penOnGlass) {
        if (q.readyMs < 0) q.readyMs = now;
        if (now - q.readyMs < kTurnWaitMs) return;
    }
    // A stroke the screen is writing or erasing is still open (the wait ran out): the screen gets
    // its lift now, so it ends as the user drew it; the rest of the stroke goes nowhere.
    if (penOwned_) {
        penOwned_ = false;
        PenEvent lift;
        lift.type = PenEvent::Type::Leave;
        lift.pos = penAt_;
        lift.eraser = penEraser_;
        lift.t_ms = now;
        Screen* s = visibleTop();
        caller_ = s;
        guard([&] { s->onPen(lift, *this); });
        caller_ = nullptr;
    }
    questionShown_ = true;
    shownSince_ = -1;     // stamped by flush() once the box is on the screen
    setSystemInk(false);  // and kept off while it shows (setSystemInk)
    pending_.push_back({q.view.rect(), Waveform::Ui});
}

bool App::questionTakes(const Gesture& g) {
    if (!confirmShown()) return answeredThisStep_;  // the rest of an answering tap's step
    // Only a finger answers, with a tap that went down once the box had been on screen a moment
    // (a tap that went down earlier was meant for what was there, however late it is handled).
    if (g.type != GestureType::Tap || g.finger == kPenFinger) return true;
    if (shownSince_ < 0 || g.downMs < shownSince_ + kConfirmGuardMs) return true;
    const std::optional<bool> yes = questions_.front().view.onTap(g.pos);
    if (!yes) return true;
    Question q = std::move(questions_.front());
    questions_.pop_front();
    questionShown_ = false;
    shownSince_ = -1;
    answeredThisStep_ = true;
    pending_.push_back({q.view.rect(), Waveform::Quality});
    log(LogLevel::Info, "confirmation %llu: %s", static_cast<unsigned long long>(q.id), *yes ? "yes" : "no");
    if (q.answered) guard([&] { q.answered(*yes); });
    return true;
}

Rect App::toastRect() const { return {kMargin, logicalH() - kTabBarH - 130, logicalW() - 2 * kMargin, 100}; }

Rect App::tabBar() const { return {0, logicalH() - kTabBarH, logicalW(), kTabBarH}; }

double App::clampedUiScale() const {
    if (uiScale_ <= 1.001) return 1.0;
    const double maxW = canvas_.width() / 1000.0;
    const double maxH = canvas_.height() / 1240.0;
    const double cap = std::max(1.0, std::min(maxW, maxH));
    return std::clamp(uiScale_, 1.0, cap);
}

int App::logicalW() const {
    return activeScale_ == 1.0 ? canvas_.width() : static_cast<int>(std::lround(canvas_.width() / activeScale_));
}

int App::logicalH() const {
    return activeScale_ == 1.0 ? canvas_.height() : static_cast<int>(std::lround(canvas_.height() / activeScale_));
}

Rect App::toDeviceRect(Rect r) const {
    const Rect devAll{0, 0, canvas_.width(), canvas_.height()};
    if (r.empty()) return {};
    if (activeScale_ == 1.0) return r.intersected(devAll);
    const int x0 = static_cast<int>(std::floor(r.x * activeScale_));
    const int y0 = static_cast<int>(std::floor(r.y * activeScale_));
    const int x1 = static_cast<int>(std::ceil((r.x + r.w) * activeScale_));
    const int y1 = static_cast<int>(std::ceil((r.y + r.h) * activeScale_));
    return Rect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)}.intersected(devAll);
}

Point App::toLogical(Point p) const {
    if (activeScale_ == 1.0) return p;
    return {static_cast<int>(std::lround(p.x / activeScale_)), static_cast<int>(std::lround(p.y / activeScale_))};
}

void App::applyScreenMetrics(const Screen* s) {
    const double next = (s && s->usesNativeScale()) ? 1.0 : clampedUiScale();
    const bool changed = std::abs(next - activeScale_) > 1e-4;
    activeScale_ = next;
    if (!changed && metrics().width == logicalW() && metrics().height == logicalH()) return;
    Metrics m = metrics();
    m.width = logicalW();
    m.height = logicalH();
    m.scale = baseScale_ * activeScale_;
    setMetrics(m);
}

void App::setUiScale(double scale) {
    const double next = std::clamp(scale > 0.5 ? scale : 1.0, 1.0, 1.5);
    if (std::abs(next - uiScale_) < 1e-4) return;
    uiScale_ = next;
    Screen* s = visibleTop();
    const int prevW = logicalW(), prevH = logicalH();
    applyScreenMetrics(s);
    if (s) {
        screenSizes_[s->serial()] = {logicalW(), logicalH()};
        if (logicalW() != prevW || logicalH() != prevH) {
            pending_.clear();
            caller_ = s;
            guard([&] { s->onResize(*this); });
            caller_ = nullptr;
            redrawAll(Waveform::Full);
        }
    }
}

void App::start() {
    showTop();
    pending_.clear();
    pending_.push_back({{0, 0, logicalW(), logicalH()}, Waveform::Full});
    flush();
    log(LogLevel::Info, "first screen presented");
}

void App::showTop() {
    setSystemInk(false);  // the screen that wants it asks again
    if (lastVisible_ && lastVisible_ != visibleTop()) {
        Screen* was = lastVisible_;
        caller_ = was;
        guard([&] { was->onHide(*this); });
        caller_ = nullptr;
    }
    lastVisible_ = visibleTop();
    Screen* s = visibleTop();
    applyScreenMetrics(s);
    if (const bool reading = s && s->isReading(); reading != reading_) {
        reading_ = reading;
        if (readingHook_) readingHook_(reading);
    }
    if (!s) return;
    const std::pair<int, int> sz{logicalW(), logicalH()};
    const auto it = screenSizes_.find(s->serial());
    const bool sizeChanged = it != screenSizes_.end() && it->second != sz;
    screenSizes_[s->serial()] = sz;
    if (s->wantsKeyboard()) keyboard().show(s->keyboardMode());
    else keyboard().hide();
    applyOrientation();  // send O:L/O:U before onShow so WM rotation starts immediately
    caller_ = s;
    guard([&] {
        s->onShow(*this);
        if (sizeChanged) s->onResize(*this);
    });
    caller_ = nullptr;
    deliverHeld(s);
    applyFullscreen();  // send PC:N/PC:T as soon as onShow loaded fullscreenReading
    redrawAll(Waveform::Quality);
}

void App::applyOrientation() {
    Screen* s = visibleTop();
    const bool landscape = s && s->isReading() && readingLandscape_ && readingLandscape_();
    const Orientation want = landscape ? Orientation::Landscape : Orientation::Portrait;
    if (want == orientation_) return;
    orientation_ = want;
    log(LogLevel::Info, "orientation: %s", landscape ? "landscape" : "portrait");
    display_.setOrientation(want);  // a Resize event follows
}

void App::applyFullscreen() {
    Screen* s = visibleTop();
    const bool want = s && s->wantsFullscreen();
    if (want == fullscreen_) return;
    fullscreen_ = want;
    log(LogLevel::Info, "fullscreen: %s", want ? "on" : "off");
    display_.setFullscreen(want);  // a Resize event follows on Kindle
}

void App::resized() {
    if (display_.width() == canvas_.width() && display_.height() == canvas_.height() &&
        display_.origin() == metrics().origin)
        return;
    const bool sameWidth = display_.width() == canvas_.width();
    const bool sizeChanged = display_.width() != canvas_.width() || display_.height() != canvas_.height();
    if (sizeChanged) canvas_.resize(display_.width(), display_.height());
    gestures_.cancel();
    Screen* s = visibleTop();
    activeScale_ = (s && s->usesNativeScale()) ? 1.0 : clampedUiScale();
    Metrics m = metrics();
    m.width = logicalW();
    m.height = logicalH();
    m.origin = display_.origin();
    m.scale = baseScale_ * activeScale_;
    setMetrics(m);
    log(LogLevel::Info, "window now %dx%d at (%d,%d)", m.width, m.height, m.origin.x, m.origin.y);
    pending_.clear();
    if (s) {
        screenSizes_[s->serial()] = {m.width, m.height};
        caller_ = s;
        guard([&] { s->onResize(*this); });
        caller_ = nullptr;
    }
    // Width unchanged (e.g. system status bar appearing/hiding in fullscreen mode):
    // repaint cleanly with Quality instead of a full-screen black flash.
    redrawAll(sameWidth ? Waveform::Quality : Waveform::Full);
}

void App::deliverHeld(Screen* s) {
    // Forget screens that are gone (their address may be reused by a new one).
    for (auto it = held_.begin(); it != held_.end();) {
        bool alive = false;
        for (const auto& stack : stacks_)
            for (const auto& x : stack) alive = alive || x.get() == it->first;
        it = alive ? std::next(it) : held_.erase(it);
    }
    auto it = held_.find(s);
    if (it == held_.end()) return;
    std::vector<SyncEvent> events = std::move(it->second);
    held_.erase(it);
    for (const auto& e : events) {
        caller_ = s;
        guard([&] { s->onSyncEvent(e, *this); });
        caller_ = nullptr;
    }
}

void App::replaceRoot(int tab, std::unique_ptr<Screen> s) {
    while (!stacks_[tab].empty()) {  // top first
        auto old = std::move(stacks_[tab].back());
        stacks_[tab].pop_back();
        retire(std::move(old));
    }
    stacks_[tab].push_back(std::move(s));
    tab_ = tab;
    showTop();
}

void App::clearTo(std::unique_ptr<Screen> s) {
    if (lock_) retire(std::move(lock_));
    for (int t = 0; t < kTabs; ++t) {
        const int tab = (tab_ + t) % kTabs;  // the visible tab first
        while (!stacks_[tab].empty()) {      // top first
            auto old = std::move(stacks_[tab].back());
            stacks_[tab].pop_back();
            retire(std::move(old));
        }
    }
    held_.clear();
    // Questions asked for what was shown go with it, unanswered.
    if (questionShown_) {
        questionShown_ = false;
        shownSince_ = -1;
    }
    questions_.clear();
    stacks_[0].push_back(std::move(s));
    tab_ = 0;
    showTop();
    pending_.push_back({{0, 0, logicalW(), logicalH()}, Waveform::Full});
}

void App::push(std::unique_ptr<Screen> s) {
    stacks_[tab_].push_back(std::move(s));
    showTop();
}

void App::pop() {
    if (stacks_[tab_].size() <= 1) return;
    auto s = std::move(stacks_[tab_].back());
    stacks_[tab_].pop_back();
    retire(std::move(s));
    showTop();
}

void App::replaceTop(std::unique_ptr<Screen> s) {
    auto& stack = stacks_[tab_];
    if (stack.size() <= 1) return push(std::move(s));  // a tab's root stays
    auto old = std::move(stack.back());
    stack.back() = std::move(s);
    retire(std::move(old));
    showTop();
}

void App::switchTab(int index) {
    if (index < 0 || index >= kTabs || stacks_[index].empty()) return;
    if (index == tab_) {
        // Tapping the current tab goes back to its root.
        if (stacks_[tab_].size() > 1) {
            while (stacks_[tab_].size() > 1) {
                auto s = std::move(stacks_[tab_].back());
                stacks_[tab_].pop_back();
                retire(std::move(s));
            }
            showTop();
        }
        return;
    }
    // Screens that close when left (plugin screens) go, with everything above them.
    auto& stack = stacks_[tab_];
    size_t keep = stack.size();
    for (size_t i = 1; i < stack.size(); ++i)
        if (stack[i]->closesWhenHidden()) {
            keep = i;
            break;
        }
    while (stack.size() > keep) {
        auto s = std::move(stack.back());
        stack.pop_back();
        retire(std::move(s));
    }
    tab_ = index;
    showTop();
}

void App::damage(Rect r, Waveform w) {
    if (caller_ && caller_ != visibleTop()) return;  // a hidden screen updated its state; it redraws when shown
    pending_.push_back({r, w});
}

void App::redrawAll(Waveform w) {
    if (caller_ && caller_ != visibleTop()) return;  // hidden screens repaint when shown
    pending_.push_back({{0, 0, logicalW(), logicalH()}, w});
}

void App::paintNow(Rect r, Waveform w, const std::function<void(cairo_t*)>& paint) {
    if (caller_ && caller_ != visibleTop()) return;
    const Rect kb = keyboard_.bounds();
    display_.setKeyboardShown(!kb.empty());
    const Rect clip = (!kb.empty() && kb.y > 0 && kb.y < logicalH()) ? Rect{0, 0, logicalW(), kb.y}
                                                                      : Rect{0, 0, logicalW(), logicalH()};
    r = r.intersected(clip);
    if (r.empty()) return;
    const Rect devR = toDeviceRect(r);
    if (devR.empty()) return;
    cairo_t* cr = canvas_.cr();
    cairo_save(cr);
    cairo_rectangle(cr, devR.x, devR.y, devR.w, devR.h);
    cairo_clip(cr);
    if (activeScale_ != 1.0) cairo_scale(cr, activeScale_, activeScale_);
    paint(cr);
    cairo_restore(cr);
    if (w == Waveform::Ink) {
        if (display_.hasFastStylusMode() && !inkDirty_.empty()) {
            const Rect u = inkDirty_.united(devR);
            // Keep hardware stylus rects under MTK's 6000 px MDP bypass threshold.
            if (static_cast<int64_t>(u.w) * u.h > 4000) {
                display_.present(canvas_, inkDirty_, Waveform::Ink);
                inkDirty_ = {};
            }
        }
        inkDirty_ = inkDirty_.united(devR);
        return;
    }
    if (w == Waveform::Highlight) {
        hlDirty_ = hlDirty_.united(devR);
        return;
    }
    display_.present(canvas_, devR, w);
}

void App::setColorScreen(bool on) {
    display_.setColorScreen(on);
    redrawAll(Waveform::Full);  // everything again, in color or without, and no ghosts of the other
}

void App::setSystemInk(bool on) {
    if (on && confirmShown()) return;  // no wet ink over the app's question
    if (on && (inkSuspendedForKeyboard_ || !keyboard_.bounds().empty())) return;  // no wet ink under the keyboard
    if (on && (background_ || (caller_ && caller_ != visibleTop()))) return;
    if (on == systemInkOn_) return;
    if (display_.setSystemInk(on)) systemInkOn_ = on;
    else inkAskFailed_ = true;  // asked again on the next tick, which comes soon (nextTimeoutMs)
}

void App::showKeyboard(KeyboardMode mode) {
    setSystemInk(false);
    display_.setKeyboardShown(true);
    const bool wantSuspend = mode == KeyboardMode::Handwriting && keyboard_.supportsHandwriting();
    if (wantSuspend && !inkSuspendedForKeyboard_) {
        display_.suspendSystemInk(true);
        inkSuspendedForKeyboard_ = true;
    }
    keyboard_.show(mode);
    if (inkSuspendedForKeyboard_ && !keyboard_.handwritingActive()) {
        inkSuspendedForKeyboard_ = false;
        display_.suspendSystemInk(false);
    }
}

void App::hideKeyboard() {
    const Rect kb = keyboard_.bounds();
    const bool wasOpen = !kb.empty() || inkSuspendedForKeyboard_;
    keyboard_.hide();
    if (!wasOpen) return;
    display_.setKeyboardShown(false);
    if (inkSuspendedForKeyboard_) {
        inkSuspendedForKeyboard_ = false;
        display_.suspendSystemInk(false);
    }
    if (!kb.empty()) damage(kb, Waveform::Quality);
}

void App::presentInk(bool force) {
    if (inkDirty_.empty() && hlDirty_.empty()) return;
    const int64_t now = clock_();
    const bool fastInk = display_.hasFastStylusMode();
    if (!inkDirty_.empty() && (force || fastInk || now - lastInkPresentMs_ >= kInkFrameMs)) {
        display_.present(canvas_, inkDirty_, Waveform::Ink);
        inkDirty_ = {};
        lastInkPresentMs_ = now;
    }
    if (!hlDirty_.empty() && (force || now - lastInkPresentMs_ >= kInkFrameMs)) {
        display_.present(canvas_, hlDirty_, Waveform::Highlight);
        hlDirty_ = {};
        lastInkPresentMs_ = now;
    }
}

// Forget what the pen was doing (its Leave or Up may never come): no palm blocking, and a pen
// stroke used as a finger is lifted.
void App::penReset(std::vector<Gesture>& gestures) {
    display_.setStylusStroke(false);
    penNear_ = false;
    penDown_ = false;
    penOwned_ = false;  // the screen had onBackground; no lift for it later
    if (penAsTouch_) {
        penAsTouch_ = false;
        auto g = gestures_.feed(TouchEvent{TouchEvent::Type::Up, kPenFinger, penTouchAt_, clock_()});
        gestures.insert(gestures.end(), g.begin(), g.end());
    }
}

void App::handlePen(const PenEvent& p, std::vector<Gesture>& gestures) {
    penLastMs_ = clock_();
    if (p.type == PenEvent::Type::Near || p.type == PenEvent::Type::Down) palmsFromFingersDown();
    if (p.type == PenEvent::Type::Down) penDown_ = true;
    if (p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave) penDown_ = false;
    if (p.type == PenEvent::Type::Leave) {
        penNear_ = false;
        penLeftMs_ = p.t_ms ? p.t_ms : clock_();
    } else {
        penNear_ = true;
    }
    // A stroke that starts on the system keyboard is the keyboard's (its own window takes it, as it
    // takes a finger): the pen is read from the digitizer, so without this the screen under the
    // keyboard saw a tap too, and a note being typed closed.
    if (p.type == PenEvent::Type::Down) penOnKeyboard_ = keyboard_.bounds().contains(p.pos);
    if (penOnKeyboard_) {
        if (p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave) penOnKeyboard_ = false;
        return;
    }
    Screen* s = visibleTop();
    if (!s) return;
    if (confirmShown()) {  // the pen never answers it, nor writes under it
        if (penAsTouch_) {  // a stroke that began before it: lifted (its tap goes nowhere)
            penAsTouch_ = false;
            auto g = gestures_.feed(TouchEvent{TouchEvent::Type::Up, kPenFinger, penTouchAt_, clock_()});
            gestures.insert(gestures.end(), g.begin(), g.end());
        }
        return;
    }
    if (p.type == PenEvent::Type::Down) display_.setStylusStroke(true);
    bool took = false;
    caller_ = s;
    guard([&] { took = s->onPen(p, *this); });
    caller_ = nullptr;
    if (p.type == PenEvent::Type::Down || p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave) presentInk(true);
    if (p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave || (p.type == PenEvent::Type::Down && !took))
        display_.setStylusStroke(false);
    if (p.type == PenEvent::Type::Down) penOwned_ = took;
    if (p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave) penOwned_ = false;
    penAt_ = p.pos;
    penEraser_ = p.eraser;
    if (p.type == PenEvent::Type::Down) penAsTouch_ = !took;  // decided for the whole stroke
    if (!penAsTouch_ || p.type == PenEvent::Type::Near) return;
    TouchEvent t{TouchEvent::Type::Move, kPenFinger, p.pos, p.t_ms ? p.t_ms : clock_()};
    penTouchAt_ = p.pos;
    if (p.type == PenEvent::Type::Down) {
        t.type = TouchEvent::Type::Down;
        gestures_.setDragAtOnce(s->dragsAtOnceFrom(p.pos));
    }
    if (p.type == PenEvent::Type::Up || p.type == PenEvent::Type::Leave) {
        t.type = TouchEvent::Type::Up;
        penAsTouch_ = false;
    }
    auto g = gestures_.feed(t);
    gestures.insert(gestures.end(), g.begin(), g.end());
}

// A finger that lands while the pen is near (or just left) is the palm: it and its later samples
// are dropped. Fingers already down when the pen came keep going (the gesture must end).
// The pen came into range while fingers were down: they were the hand resting before the pen
// arrived. They become palms (their later samples are dropped) and the gesture they began is
// forgotten: a tap or a swipe is only decided on lift, so it never happens.
void App::palmsFromFingersDown() {
    bool any = false;
    for (int id : fingersDown_)
        if (std::find(palmFingers_.begin(), palmFingers_.end(), id) == palmFingers_.end()) {
            palmFingers_.push_back(id);
            any = true;
        }
    if (any && !penAsTouch_) gestures_.cancel();
}

bool App::palmBlocked(const TouchEvent& t) {
    if (t.type == TouchEvent::Type::Down) fingersDown_.insert(t.id);
    if (t.type == TouchEvent::Type::Up) fingersDown_.erase(t.id);
    auto it = std::find(palmFingers_.begin(), palmFingers_.end(), t.id);
    if (t.type == TouchEvent::Type::Down) {
        // Near only while it keeps reporting: a Leave that never came must not block touch forever.
        const bool near = penNear_ && clock_() - penLastMs_ < (penDown_ ? kPenDownStaleMs : kPenStaleMs);
        const bool palm = near || (penLeftMs_ >= 0 && t.t_ms - penLeftMs_ < kPalmMs);
        if (palm && it == palmFingers_.end()) palmFingers_.push_back(t.id);
        if (!palm && it != palmFingers_.end()) palmFingers_.erase(it);
        return palm;
    }
    if (it == palmFingers_.end()) return false;
    if (t.type == TouchEvent::Type::Up) palmFingers_.erase(it);
    return true;
}

void App::guard(const std::function<void()>& f) {
    try {
        f();
    } catch (const DbError& e) {
        // Busy behind a long sync transaction, disk full, storage gone: say so, keep running.
        log(LogLevel::Warn, "library error on the UI thread: %s", e.what());
        toast(e.diskFull() ? "Storage is full." : "The library is busy. Try again in a moment.");
    }
}

void App::handle(const Gesture& g) {
    if (g.type == GestureType::Tap || g.type == GestureType::LongPress || g.type == GestureType::Swipe ||
        g.type == GestureType::DragEnd || g.type == GestureType::LongPressUp) {
        static const char* names[] = {"tap", "long press", "drag start", "drag move", "drag end", "swipe", "lift"};
        log(LogLevel::Debug, "%s at %d,%d", names[static_cast<int>(g.type)], g.pos.x, g.pos.y);
    }
    if (questionTakes(g)) return;
    Screen* s = visibleTop();
    if (!s) return;
    if (s->showsTabBar() && tabBar().contains(g.pos)) {
        if (g.type != GestureType::Tap) return;
        for (int i = 0; i < kTabs; ++i) {
            Rect r = tabRect(tabBar(), i, kTabs);
            if (!r.contains(g.pos)) continue;
            // Instant feedback on the tab bar (fast waveform), then the new screen.
            const Rect tb = tabBar();
            const Rect devTb = toDeviceRect(tb);
            cairo_t* cr = canvas_.cr();
            cairo_save(cr);
            cairo_rectangle(cr, devTb.x, devTb.y, devTb.w, devTb.h);
            cairo_clip(cr);
            if (activeScale_ != 1.0) cairo_scale(cr, activeScale_, activeScale_);
            drawTabBar(cr, tb, kTabNames, i);
            cairo_restore(cr);
            display_.present(canvas_, devTb, Waveform::Ui);
            switchTab(i);
        }
        return;
    }
    caller_ = s;
    guard([&] { s->onGesture(g, *this); });
    caller_ = nullptr;
    if (g.type == GestureType::DragEnd || g.type == GestureType::LongPressUp || g.type == GestureType::Tap) presentInk(true);
}

void App::beat(const char* doing) {
    const int64_t now = clock_();
    // "idle" is the wait for input: only work can be slow.
    if (phaseStartMs_ >= 0 && now - phaseStartMs_ > 700 && std::string(phase_) != "idle") {
        if (slowLog_) slowLog_(now - phaseStartMs_, phase_);
        else log(LogLevel::Warn, "slow UI step: %lld ms in %s", static_cast<long long>(now - phaseStartMs_), phase_);
    }
    phase_ = doing;
    phaseStartMs_ = now;
    if (heartbeat_) heartbeat_(doing);
}

void App::wakeAt(int64_t ms) {
    if (wakeAt_ < 0 || ms < wakeAt_) wakeAt_ = ms;
}

int App::nextTimeoutMs() const {
    if (!pending_.empty() || !deferred_.empty() || keyboard_.hasPendingEvents()) return 0;  // asked for outside a step (main's toasts)
    const int64_t now = clock_();
    int64_t due = -1;
    auto at = [&](int64_t ms) {
        if (ms >= 0 && (due < 0 || ms < due)) due = ms;
    };
    at(wakeAt_);
    at(gestures_.nextDueMs());
    if (!inkDirty_.empty() || !hlDirty_.empty()) at(lastInkPresentMs_ + kInkFrameMs);
    if (toastShown_) at(toastUntil_);
    // A question waiting for a page turn to land or the pen to lift: looked at every step.
    if (!questions_.empty() && !questionShown_ && !background_) at(now + kBusyMs);
    if (inkAskFailed_) at(now + kBusyMs);
    // The storage check, while in front (asleep or behind the Kindle's home, nothing is written:
    // Foreground checks at once). periodMs == 0 disables periodic polling (MTP Kindles).
    if (watchdog_ && watchdogPeriodMs_ > 0 && !background_) at(lastWatchdogMs_ + watchdogPeriodMs_);
    if (due < 0) return -1;
    return static_cast<int>(std::clamp<int64_t>(due - now, 0, INT_MAX));
}

void App::step(int timeout_ms) {
    beat("system ink");
    answeredThisStep_ = false;
    inkAskFailed_ = false;  // set again by a request the display doesn't do, from here on
    // Wet ink on where no screen takes handwriting (a pause that failed, e.g. the handler was
    // busy): ask again, whichever screen is showing.
    if (systemInkOn_) {
        const Screen* top = visibleTop();
        if (background_ || !top || !top->wantsSystemInk()) setSystemInk(false);
    }
    std::vector<InputEvent> events;
    if (!inkDirty_.empty() || !hlDirty_.empty())
        timeout_ms = timeout_ms < 0 ? static_cast<int>(kInkFrameMs) : std::min<int>(timeout_ms, static_cast<int>(kInkFrameMs));
    beat("idle");  // waiting: the stall watchdog sleeps too
    if (!display_.pollEvents(events, timeout_ms)) {
        closed_ = true;
        return;
    }
    {
        std::vector<KeyEvent> imeKeys;
        keyboard_.pollEvents(imeKeys);
        for (KeyEvent& k : imeKeys) {
            InputEvent e;
            e.kind = InputEvent::Kind::Key;
            e.key = std::move(k);
            events.push_back(std::move(e));
        }
    }
    beat("input");
    wakeAt_ = -1;  // asked again, during this step, by whatever still waits for time
    std::vector<Gesture> gestures;
    for (const InputEvent& e : events) {
        switch (e.kind) {
            case InputEvent::Kind::Touch: {
                TouchEvent te = e.touch;
                te.pos = toLogical(te.pos);
                if (palmBlocked(te)) break;
                if (te.type == TouchEvent::Type::Down) {
                    const Screen* top = visibleTop();
                    gestures_.setDragAtOnce(top && top->dragsAtOnceFrom(te.pos));
                }
                auto g = gestures_.feed(te);
                gestures.insert(gestures.end(), g.begin(), g.end());
                break;
            }
            case InputEvent::Kind::Key:
                if (confirmShown()) break;  // it waits for its answer
                if (Screen* s = visibleTop()) {
                    caller_ = s;
                    guard([&] { s->onKey(e.key, *this); });
                    caller_ = nullptr;
                }
                break;
            case InputEvent::Kind::Background:
                log(LogLevel::Info, "background");
                setSystemInk(false);  // a system dialog over us: no ink, and the pen is not ours
                background_ = true;
                gestures_.cancel();
                fingersDown_.clear();
                palmFingers_.clear();
                penReset(gestures);
                if (Screen* s = visibleTop()) {
                    caller_ = s;
                    guard([&] { s->onBackground(*this); });
                    caller_ = nullptr;
                }
                if (lifecycle_) lifecycle_(false);
                break;
            case InputEvent::Kind::Resize:
                resized();
                break;
            case InputEvent::Kind::Pen: {
                PenEvent pe = e.pen;
                pe.pos = toLogical(pe.pos);
                if (!background_) handlePen(pe, gestures);
                else if (pe.type == PenEvent::Type::Leave) penNear_ = penDown_ = penOwned_ = false;
                break;
            }
            case InputEvent::Kind::Foreground:
                log(LogLevel::Info, "foreground");
                background_ = false;
                gestures_.cancel();
                fingersDown_.clear();
                palmFingers_.clear();
                penReset(gestures);
                // Once, with a flash: not again where the display has just done so (the Kindle's
                // Expose after the screensaver), which would flash the whole screen twice.
                redrawAll(display_.repaintsOnForeground() ? Waveform::Quality : Waveform::Full);
                watchdogDue_ = true;  // the storage check, now (even when periodic polling is off)
                if (lifecycle_) lifecycle_(true);
                break;
        }
    }
    if (display_.hasFastStylusMode() && !inkDirty_.empty()) presentInk(true);
    auto ticked = gestures_.tick(clock_());
    gestures.insert(gestures.end(), ticked.begin(), ticked.end());
    for (const Gesture& g : gestures) {
        if (quit_) break;
        handle(g);
    }

    beat("sync events");
    SyncEvent ev;
    while (sync().poll(ev)) {  // the open account's worker (none: the constructor's)
        if (hook_) {
            caller_ = nullptr;
            guard([&] { hook_(ev, *this); });
        }
        const bool reloads = ev.kind == SyncEvent::Kind::SyncFinished || ev.kind == SyncEvent::Kind::PushFinished ||
                             ev.kind == SyncEvent::Kind::AnnotationsReady;
        // Something to tell though nothing failed (a refused read tag): whichever screen is up.
        if ((ev.kind == SyncEvent::Kind::SyncFinished || ev.kind == SyncEvent::Kind::PushFinished) && !ev.report.notices.empty())
            toast(ev.report.notices.front() +
                  (ev.report.notices.size() > 1 ? " (and " + std::to_string(ev.report.notices.size() - 1) + " more)" : ""));
        for (auto& stack : stacks_)
            for (auto& s : stack) {
                if (reloads && s.get() != visibleTop()) {
                    auto& held = held_[s.get()];
                    // Keep the latest of each (per book, for annotations).
                    held.erase(std::remove_if(held.begin(), held.end(),
                                              [&](const SyncEvent& h) {
                                                  return h.kind == ev.kind && h.attachmentKey == ev.attachmentKey;
                                              }),
                               held.end());
                    held.push_back(ev);
                    continue;
                }
                caller_ = s.get();
                guard([&] { s->onSyncEvent(ev, *this); });
                caller_ = nullptr;
            }
    }
    if (pollHook_) {
        beat("plugin events");
        caller_ = nullptr;
        guard(pollHook_);
    }
    if (toastShown_ && clock_() >= toastUntil_) {
        toast_.clear();
        toastShown_ = false;
        pending_.push_back({toastRect(), Waveform::Quality});
    }
    beat("screen tick");
    if (Screen* s = visibleTop()) {
        caller_ = s;
        guard([&] { s->onTick(*this); });
        caller_ = nullptr;
    }
    if (watchdog_ && (watchdogDue_ || (watchdogPeriodMs_ > 0 && clock_() - lastWatchdogMs_ >= watchdogPeriodMs_))) {
        watchdogDue_ = false;
        lastWatchdogMs_ = clock_();
        if (!watchdog_()) quit_ = true;
    }
    showQuestion();  // after the tick: a page turn may just have landed
    auto deferred = std::move(deferred_);
    deferred_.clear();
    for (auto& f : deferred) guard(f);
    applyFullscreen();  // e.g. reader menus opened or closed during this step
    beat("drawing");
    presentInk(false);
    flush();
    while (!graveyard_.empty()) graveyard_.pop_back();  // newest (topmost) first
    beat("idle");
}

void App::flush() {
    const Rect kb = keyboard_.bounds();
    display_.setKeyboardShown(!kb.empty());  // before anything is shown under it
    if (!lastKb_.empty() && (kb.empty() || kb.y > lastKb_.y)) pending_.push_back({lastKb_, Waveform::Quality});
    lastKb_ = kb;
    if (pending_.empty() || !visibleTop()) return;
    const Rect all{0, 0, logicalW(), logicalH()};
    // Never paint or trigger an e-ink refresh over the system keyboard (avoids clobbering
    // Amazon's HWR mode-switcher toolbar icons at the top of the keyboard window).
    const Rect visible = (!kb.empty() && kb.y > 0 && kb.y < logicalH()) ? Rect{0, 0, logicalW(), kb.y} : all;
    Rect fast, ui, quality, full;
    // Fast regions are merged, unless the screen draws a moving frame (an area being dragged):
    // then its thin edges stay apart, while few, not refreshed as the whole box they enclose.
    std::vector<Rect> fastParts;
    for (const auto& [r, w] : pending_) {
        const Rect clipped = r.intersected(visible);
        if (clipped.empty()) continue;
        Rect& u = w == Waveform::Fast || w == Waveform::Ink         ? fast
                : w == Waveform::Ui || w == Waveform::Highlight     ? ui
                : w == Waveform::Quality                            ? quality
                                                                    : full;
        u = u.united(clipped);
        if (w == Waveform::Fast) fastParts.push_back(clipped);
    }
    constexpr size_t kFastParts = 16;
    const bool fastApart = visibleTop()->fastPartsApart() && fastParts.size() <= kFastParts && fastParts.size() > 1 &&
                           std::none_of(pending_.begin(), pending_.end(), [](const auto& d) { return d.second == Waveform::Ink; });
    pending_.clear();
    if (quality == all && !visibleTop()->flashesItself() && ++fullChanges_ % kFlashEvery == 0) {
        full = all;
        quality = {};
    }
    // Only what will be shown is drawn: a tap's feedback doesn't redraw (and on the reader,
    // re-blit) the whole screen. Outside it the canvas keeps what was drawn there last.
    const Rect shown = full.united(quality).united(ui).united(fast);
    if (shown.empty()) return;  // nothing on the screen (an empty paint region would mean all of it)
    cairo_t* cr = canvas_.cr();
    const PluginConfirm* question = confirmShown();
    // Moving box frame (area / zoom drag): draw and present ONLY the thin edge strips, never the
    // giant enclosed union rectangle (which would re-blit millions of pixels on every drag frame).
    if (fastApart && full.empty() && quality.empty() && ui.empty() && !visibleTop()->showsTabBar() &&
        toast_.empty() && !question) {
        for (const Rect& part : fastParts) {
            const Rect devPart = toDeviceRect(part);
            if (devPart.empty()) continue;
            cairo_save(cr);
            cairo_rectangle(cr, devPart.x, devPart.y, devPart.w, devPart.h);
            cairo_clip(cr);
            if (activeScale_ != 1.0) cairo_scale(cr, activeScale_, activeScale_);
            canvas_.setPaintRegion(part);
            guard([&] { visibleTop()->draw(canvas_); });
            canvas_.setPaintRegion({});
            cairo_restore(cr);
            cairo_reset_clip(cr);
            cairo_identity_matrix(cr);
            display_.present(canvas_, devPart, Waveform::Fast);
        }
        return;
    }
    const Rect devShown = toDeviceRect(shown);
    cairo_save(cr);
    cairo_rectangle(cr, devShown.x, devShown.y, devShown.w, devShown.h);
    cairo_clip(cr);
    if (activeScale_ != 1.0) {
        if (devShown == Rect{0, 0, canvas_.width(), canvas_.height()}) {
            cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
            cairo_rectangle(cr, 0, 0, canvas_.width(), canvas_.height());
            cairo_fill(cr);
        }
        cairo_scale(cr, activeScale_, activeScale_);
    }
    canvas_.setPaintRegion(shown);
    guard([&] { visibleTop()->draw(canvas_); });
    if (visibleTop()->showsTabBar()) drawTabBar(cr, tabBar(), kTabNames, tab_);
    if (!toast_.empty() && !lock_) {
        drawToast(cr, toastRect(), toast_);
        toastShown_ = true;
    }
    if (question) question->draw(cr);
    canvas_.setPaintRegion({});
    cairo_restore(cr);
    cairo_reset_clip(cr);  // even if a screen's draw threw between its own save and restore
    cairo_identity_matrix(cr);
    if (!full.empty()) {
        display_.present(canvas_, devShown, Waveform::Full);
        if (devShown.united(inkDirty_) == devShown) inkDirty_ = {};  // already on screen, in full quality
        if (devShown.united(hlDirty_) == devShown) hlDirty_ = {};
    } else {
        const Rect devQuality = toDeviceRect(quality);
        if (!devQuality.empty() && devQuality.united(inkDirty_) == devQuality) inkDirty_ = {};
        if (!devQuality.empty() && devQuality.united(hlDirty_) == devQuality) hlDirty_ = {};
        if (fastApart)
            for (const Rect& r : fastParts) display_.present(canvas_, toDeviceRect(r), Waveform::Fast);
        else if (!fast.empty())
            display_.present(canvas_, toDeviceRect(fast), Waveform::Fast);
        if (!ui.empty()) display_.present(canvas_, toDeviceRect(ui), Waveform::Ui);
        if (!devQuality.empty()) display_.present(canvas_, devQuality, Waveform::Quality);
    }
    if (question && shownSince_ < 0) shownSince_ = clock_();  // its tap guard counts from now
}

int App::run() {
    while (!quit_ && !closed_ && visibleTop()) step(nextTimeoutMs());
    return exitCode_;
}

}  // namespace zk
