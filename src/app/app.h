#pragma once
// The UI thread's loop: input -> gestures -> the visible screen; sync events -> all screens;
// damaged regions -> one present per waveform (spec §7.6).

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <vector>

#include "app/device_settings.h"
#include "screens/plugin_confirm.h"
#include "screens/screen.h"

namespace zk {

class AccountSession;  // app/session.h

class App final : public Nav {
public:
    static constexpr int kTabs = 4;
    static constexpr int kFlashEvery = 6;  // every 6th full-screen change is a Full refresh

    App(Display&, Library&, SyncControl&, Keyboard&, std::function<int64_t()> clock = {});
    ~App();  // screens are destroyed top first (a pushed screen may refer to the one under it)
    void closeAll();  // the same, now: main closes the readers before waiting for their workers

    void setRoot(int tab, std::unique_ptr<Screen>);
    void start();               // shows tab 0 with a Full refresh
    void step(int timeout_ms);  // one loop iteration; waits for input up to timeout_ms (-1: no limit)
    int run();                  // until quit or the window closes; returns the exit code
    // How long the next step may wait for input (battery): until the earliest thing due (a long
    // press, the toast's end, an ink frame, a timer asked with wakeAt, the storage check while in
    // front), kBusyMs while something is polled (a waiting question, wet ink to ask again for),
    // 0 when work is waiting, and -1 (no limit) when nothing is due. Workers wake it themselves.
    int nextTimeoutMs() const;
    static constexpr int64_t kBusyMs = 50;
    void wakeAt(int64_t ms) override;
    bool quitting() const { return quit_; }
    const std::string& lastToast() const { return lastToast_; }
    Rect tabBarRect() const { return tabBar(); }
    Rect toastRect() const;  // above the tab bar, centred

    // Nav
    void push(std::unique_ptr<Screen>) override;
    void pop() override;
    void replaceTop(std::unique_ptr<Screen>) override;
    void switchTab(int index) override;
    void damage(Rect, Waveform) override;
    void redrawAll(Waveform) override;
    void paintNow(Rect, Waveform, const std::function<void(cairo_t*)>&) override;
    bool systemInk() const override { return display_.systemInk(); }
    void setSystemInk(bool on) override;
    void setSystemInkWidth(int px) override { display_.setSystemInkWidth(px); }
    void setSystemInkRect(Rect r) override { display_.setSystemInkRect(r); }
    ColorCaps colorCaps() const override { return display_.colorCaps(); }
    void setColorScreen(bool on) override;
    void setUiScale(double scale) override;
    double uiScale() const override { return clampedUiScale(); }
    void setAutoUiScale(double scale) { autoUiScale_ = scale > 0.5 ? scale : 1.0; }
    double autoUiScale() const override { return autoUiScale_; }
    double activeUiScale() const { return activeScale_; }
    // Palm rejection: touches are ignored while the pen is in range and this long after it left.
    static constexpr int64_t kPalmMs = 700;
    // No pen event this long: not near any more (a Leave may have been lost). A pen held still
    // sends nothing, so this is long; on the glass, longer still.
    static constexpr int64_t kPenStaleMs = 10'000;
    static constexpr int64_t kPenDownStaleMs = 30'000;
    // Ink reaches the screen at most once per frame, as one update for everything drawn since:
    // an e-ink update per pen sample queues hundreds of them and the line lags in pieces.
    static constexpr int64_t kInkFrameMs = 18;
    SyncControl& sync() override;
    void setSync(SyncControl& s) { sync_ = &s; }
    // Replace a tab's root and show it (e.g. Home after Setup).
    void replaceRoot(int tab, std::unique_ptr<Screen>);
    // Every screen of every tab closed (top first; destroyed after the step, as a pop), and `s`
    // the only one, Home's root: leaving an account, no screen keeps anything of it. Questions
    // waiting go unanswered. The other tabs stay empty until setRoot.
    void clearTo(std::unique_ptr<Screen> s);
    // The lock (spec: multiple accounts, PIN): `s` (the PIN pad) covers whatever shows, every tab
    // and the app's own questions, and takes every gesture, key and pen stroke; nothing under it is
    // closed (the reader keeps its page), and what is pushed meanwhile goes under it. Toasts wait.
    // A second lock() replaces the first. unlock() shows what was under it again; clearTo() (a
    // switch) ends the lock too.
    void lock(std::unique_ptr<Screen> s);
    void unlock();
    bool locked() const { return lock_ != nullptr; }
    // Run after the current loop iteration (safe to replace the calling screen).
    void defer(std::function<void()> f) { deferred_.push_back(std::move(f)); }
    void setLifecycleHook(std::function<void(bool foreground)> f) { lifecycle_ = std::move(f); }
    // Told when reading (Screen::isReading: the reader or its panels) starts or stops being what
    // shows: the periodic sync rests while the reader reads (app/lifecycle.h).
    void setReadingHook(std::function<void(bool reading)> f) { readingHook_ = std::move(f); }
    // Told what each part of a step is doing (the stall watchdog's beat).
    void setHeartbeat(std::function<void(const char* doing)> f) { heartbeat_ = std::move(f); }
    // Whether reading screens turn to landscape (the user's setting; read whenever it matters).
    void setReadingLandscape(std::function<bool()> f) { readingLandscape_ = std::move(f); }
    void orientationChanged() override { applyOrientation(); }
    // A part of a step that took longer than 0.7 s (default: a warning in the log).
    void setSlowStepLog(std::function<void(int64_t ms, const char* doing)> f) { slowLog_ = std::move(f); }
    // Checked every `periodMs` (0 = Foreground-only, no periodic wakeups); returning false quits the app.
    void setWatchdog(std::function<bool()> ok, int64_t periodMs) {
        watchdog_ = std::move(ok);
        watchdogPeriodMs_ = periodMs;
        watchdogDue_ = false;
    }
    // The library and the sync are the session's while there is one (app/session.h); without one,
    // the library given to the constructor (main: an empty one, before Setup) and setSync's.
    // Nothing here keeps the session's library: screens ask nav.library() each time.
    Library& library() override;
    void setSession(AccountSession* s) { session_ = s; }
    AccountSession* session() const { return session_; }
    DeviceSettings& device() override { return *device_; }
    // Where the device settings are kept (default: in memory only, for tests).
    void setDeviceSettings(DeviceSettings& d) { device_ = &d; }
    Keyboard& keyboard() override { return keyboardProxy_; }
    int64_t nowMs() const override { return clock_(); }
    // A system dialog or the screensaver is over the app (the Kindle may be asleep).
    bool inBackground() const { return background_; }
    void quit() override { quit_ = true; }
    void restart() override {
        exitCode_ = 75;
        quit_ = true;
    }
    void toast(const std::string& text) override;
    const Screen* top() const override { return visibleTop(); }

    // Called with every sync event before the screens see it (the open flow's download states).
    void setEventHook(std::function<void(const SyncEvent&, Nav&)> hook) { hook_ = std::move(hook); }
    // Called every loop iteration after the sync events (the plugin host's events). The loop runs
    // on input, workers' wakes and deadlines only: what the hook waits for by time asks wakeAt.
    void setPollHook(std::function<void()> hook) { pollHook_ = std::move(hook); }
    // Where the screens' plugin events go (the plugin host's queue); none until set.
    PluginSink& plugins() override { return *pluginSink_; }
    void setPluginSink(PluginSink& s) { pluginSink_ = &s; }
    PluginEntries* pluginEntries() override { return pluginEntries_; }
    void setPluginEntries(PluginEntries* e) { pluginEntries_ = e; }
    CatalogService* catalog() override { return catalog_; }
    void setCatalog(CatalogService* c) { catalog_ = c; }

    // The app's own confirmation (a plugin's removal): drawn over whatever screen shows, taking
    // every gesture, key and pen stroke until one of its buttons answers it; `answered` is then
    // called once. It waits while a page turn is under way or the pen is on the glass (at most
    // kTurnWaitMs; a stroke still open then gets its lift first) or a system dialog is over the app; more questions wait their turn, each shown one step after the last went.
    // Only a finger tap answers (never the pen), and only one that went down kConfirmGuardMs or
    // more after the box was first presented (one that went down earlier was meant for what was
    // there). No system ink while it shows.
    static constexpr int64_t kTurnWaitMs = 3000;
    static constexpr int64_t kConfirmGuardMs = 500;
    void confirm(uint64_t id, PluginConfirm, std::function<void(bool yes)> answered);
    // Takes the question away unanswered (waiting or shown); nothing if it is gone already.
    void withdrawConfirm(uint64_t id);
    const PluginConfirm* confirmShown() const;
    int64_t confirmShownSince() const { return shownSince_; }  // first presented (-1: not yet)

private:
    Screen* visibleTop() const;
    void showTop();
    void handle(const Gesture&);
    void guard(const std::function<void()>&);  // runs screen code; DbError -> a toast
    void flush();
    Rect tabBar() const;
    double clampedUiScale() const;
    void applyScreenMetrics(const Screen* s);
    int logicalW() const;
    int logicalH() const;
    Rect toDeviceRect(Rect r) const;
    Point toLogical(Point p) const;

    Display& display_;
    Library& lib_;
    AccountSession* session_ = nullptr;
    DeviceSettings memoryDevice_{""};
    DeviceSettings* device_ = &memoryDevice_;
    SyncControl* sync_;
    Keyboard& keyboard_;
    // Routes every show/hide through App so WetInk is paused/released before the HWR keyboard opens
    // and restored once it closes.
    class KeyboardProxy final : public Keyboard {
    public:
        explicit KeyboardProxy(App& app) : app_(app) {}
        void show() override { show(KeyboardMode::Plain); }
        void show(KeyboardMode mode) override { app_.showKeyboard(mode); }
        void hide() override { app_.hideKeyboard(); }
        Rect bounds() const override { return app_.keyboard_.bounds(); }
        bool supportsHandwriting() const override { return app_.keyboard_.supportsHandwriting(); }
        bool handwritingActive() const override { return app_.keyboard_.handwritingActive(); }
        void pollEvents(std::vector<KeyEvent>& out) override { app_.keyboard_.pollEvents(out); }
        bool hasPendingEvents() const override { return app_.keyboard_.hasPendingEvents(); }

    private:
        App& app_;
    };
    KeyboardProxy keyboardProxy_{*this};
    void showKeyboard(KeyboardMode mode);
    void hideKeyboard();
    bool inkSuspendedForKeyboard_ = false;
    std::function<int64_t()> clock_;
    Canvas canvas_;
    GestureRecognizer gestures_;
    std::array<std::vector<std::unique_ptr<Screen>>, kTabs> stacks_;
    std::unique_ptr<Screen> lock_;  // over everything while set (lock())
    int tab_ = 0;
    const Screen* caller_ = nullptr;  // screen currently handling a callback, for damage()
    std::vector<std::pair<Rect, Waveform>> pending_;
    int fullChanges_ = 0;
    bool quit_ = false;
    int exitCode_ = 0;
    std::function<void(const SyncEvent&, Nav&)> hook_;
    std::vector<std::function<void()>> deferred_;
    std::function<void(const char*)> heartbeat_;
    std::function<bool()> readingLandscape_;
    Orientation orientation_ = Orientation::Portrait;
    bool fullscreen_ = false;
    double baseScale_ = 1.0;    // initial metrics().scale (ScaledDisplay on low-DPI devices)
    double uiScale_ = 1.0;      // user-selected UI scale (1.0 / 1.2 / 1.35)
    double autoUiScale_ = 1.0;  // detected Kindle Display Size (1.0 Standard / 1.2 Large)
    double activeScale_ = 1.0;  // currently active cairo_scale (1.0 on ReaderScreen)
    std::map<uint64_t, std::pair<int, int>> screenSizes_;  // last logical size seen per screen serial
    void applyOrientation();  // the visible screen and the setting decide
    void applyFullscreen();   // hide/show Kindle system top bar (PC:N / PC:T)
    void resized();           // the display turned: new metrics, canvas, layout
    // Events that make a screen reload (a finished sync, …) wait while it is hidden: reloading
    // every tab's lists at once froze the UI for 1.3 s on the Kindle after each sync.
    std::map<const Screen*, std::vector<SyncEvent>> held_;
    void deliverHeld(Screen*);
    std::function<void(int64_t, const char*)> slowLog_;
    const char* phase_ = "idle";
    int64_t phaseStartMs_ = -1;
    void beat(const char* doing);
    // Screens removed during a step; destroyed after it, so a screen may pop itself and return.
    std::vector<std::unique_ptr<Screen>> graveyard_;
    std::function<void(bool)> lifecycle_;
    std::function<void(bool)> readingHook_;
    bool reading_ = false;  // the visible screen is reading's (as last told to readingHook_)
    std::function<bool()> watchdog_;
    int64_t watchdogPeriodMs_ = 0, lastWatchdogMs_ = 0;
    bool watchdogDue_ = false;
    std::string toast_, lastToast_;
    int64_t toastUntil_ = 0;
    bool toastShown_ = false;
    bool closed_ = false;
    // The pen to the visible screen; a stroke it doesn't take is fed to the gestures as a touch.
    void handlePen(const PenEvent&, std::vector<Gesture>& gestures);
    static constexpr int kPenFinger = zk::kPenFinger;  // the touch id of a pen stroke used as a finger
    bool penAsTouch_ = false;
    std::set<int> fingersDown_;  // touches down now (from the display, palms included)
    void palmsFromFingersDown();
    bool penOnKeyboard_ = false;  // this stroke began on the system keyboard: not ours
    Point penTouchAt_;
    int64_t penLastMs_ = 0;
    void penReset(std::vector<Gesture>& gestures);
    void close(Screen&);                     // onClose, as the caller
    void retire(std::unique_ptr<Screen>);    // onClose, then to the graveyard
    Screen* lastVisible_ = nullptr;          // for onHide
    bool palmBlocked(const TouchEvent&);
    bool penNear_ = false;
    bool penDown_ = false;  // on the glass
    // A stroke the screen took (writing, erasing) and hasn't had its lift yet; where the pen was
    // last, with which end: a question showing mid-stroke gives the screen a lift there.
    bool penOwned_ = false;
    Point penAt_;
    bool penEraser_ = false;
    int64_t penLeftMs_ = -1;
    std::vector<int> palmFingers_;  // fingers that went down while the pen was near
    void presentInk(bool force);
    bool systemInkOn_ = false;
    bool inkAskFailed_ = false;  // the display didn't do the last setSystemInk: asked again soon
    int64_t wakeAt_ = -1;        // the earliest wakeAt since the last wait (-1: none)
    bool background_ = false;  // a system dialog or the screensaver is over the app
    Rect inkDirty_;
    Rect hlDirty_;
    Rect lastKb_;  // last keyboard bounds observed in flush() (repainted if it shrinks or hides)
    int64_t lastInkPresentMs_ = -1'000'000;
    std::function<void()> pollHook_;
    PluginSink* pluginSink_ = &nullPluginSink();
    PluginEntries* pluginEntries_ = nullptr;
    CatalogService* catalog_ = nullptr;
    struct Question {
        uint64_t id = 0;
        PluginConfirm view;
        std::function<void(bool)> answered;
        int64_t readyMs = -1;  // first seen waiting on a page turn
    };
    std::deque<Question> questions_;  // the front one is shown when questionShown_
    bool questionShown_ = false;
    int64_t shownSince_ = -1;  // when the box was first presented (-1: not yet)
    bool answeredThisStep_ = false;   // the rest of this step's gestures are not for the next one
    void showQuestion();              // the front question, if nothing stops it now
    bool questionTakes(const Gesture&);  // true if the shown question took the gesture
};

}  // namespace zk
