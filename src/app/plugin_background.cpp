#include "app/plugin_background.h"

namespace zk {

BackgroundRound::BackgroundRound(KeepAwake&, std::function<void(uint64_t)> run, std::function<void()> cancel,
                                 std::function<bool()> ready)
    : run_(std::move(run)), cancel_(std::move(cancel)), ready_(std::move(ready)) {}

BackgroundRound::~BackgroundRound() { release(); }

void BackgroundRound::release() {
    if (!holding_) return;
    holding_ = false;
}

void BackgroundRound::onSyncEvent(const SyncEvent& e, bool awake, int64_t nowMs) {
    if (e.kind != SyncEvent::Kind::SyncFinished || e.error || !awake) return;
    if (ready_ && !ready_()) return;
    // Do not acquire preventScreenSaver here: on Kindle OS it blocks the physical power button
    // (which would prevent onSleep() from firing). Plugin background tasks cancel cleanly on sleep.
    holding_ = true;
    endsAt_ = nowMs + kCapMs;
    run_(++round_);
}

void BackgroundRound::done(uint64_t round) {
    if (round == round_) release();
}

void BackgroundRound::tick(int64_t nowMs) {
    if (holding_ && nowMs >= endsAt_) release();
}

void BackgroundRound::onSleep() {
    cancel_();
    release();
}

}  // namespace zk
