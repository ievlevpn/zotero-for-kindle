#include "screens/sync_status.h"

#include <climits>
#include <cmath>

#include "ui/paint.h"
#include "ui/theme.h"

namespace zk {

std::string thousands(int64_t n) {
    std::string s = std::to_string(n < 0 ? -n : n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), ",");
    return n < 0 ? "-" + s : s;
}

void SyncStatus::onEvent(const SyncEvent& e, int64_t nowMs) {
    switch (e.kind) {
        case SyncEvent::Kind::SyncStarted:
            syncing_ = true;
            progress_ = {};
            break;
        case SyncEvent::Kind::SyncProgress:
            syncing_ = true;
            progress_ = e.progress;
            break;
        case SyncEvent::Kind::SyncFinished:
            if (e.localOnly) break;  // local removal reload: not a network sync
            syncing_ = false;
            lastFinishedMs_ = nowMs;
            error_ = e.error;
            if (!e.error) pushError_.reset();  // clean sync clears any stale pushError_ (e.g. deleted local edit)
            groupProblem_.clear();
            if (!e.report.groupErrors.empty()) {
                const auto& first = e.report.groupErrors.front();
                size_t groups = 0;
                for (size_t i = 0; i < e.report.groupErrors.size(); ++i) {
                    bool seen = false;
                    for (size_t j = 0; j < i; ++j) seen = seen || e.report.groupErrors[j].lib == e.report.groupErrors[i].lib;
                    groups += !seen;
                }
                groupProblem_ = groups == 1 ? (first.name.empty() ? "A group" : first.name) + ": can't sync"
                                            : std::to_string(groups) + " group libraries can't sync";
            }
            break;
        case SyncEvent::Kind::PushStarted:
            uploading_ = e.total;
            break;
        case SyncEvent::Kind::PushFinished:
            uploading_ = 0;
            pushError_ = e.error;
            break;
        default: break;
    }
}

std::string SyncStatus::line(int64_t nowMs) const {
    if (uploading_ > 0) return "Uploading " + thousands(uploading_) + (uploading_ == 1 ? " change…" : " changes…");
    if (syncing_) {
        // A group's pass names it: "Syncing Lab group… 1,200 of 6,560".
        const std::string what = progress_.library.empty() ? "Syncing…" : "Syncing " + progress_.library + "…";
        return progress_.total > 0 ? what + " " + thousands(progress_.done) + " of " + thousands(progress_.total) : what;
    }
    if (lastFinishedMs_ < 0 || hasError()) return {};
    if (!groupProblem_.empty()) return groupProblem_;
    const int64_t minutes = (nowMs - lastFinishedMs_) / 60'000;
    if (minutes < 1) return "Synced just now";
    if (minutes < 60) return "Synced " + std::to_string(minutes) + " min ago";
    const int64_t hours = minutes / 60;
    if (hours < 24) return "Synced " + std::to_string(hours) + (hours == 1 ? " hr ago" : " hrs ago");
    const int64_t days = hours / 24;
    return "Synced " + std::to_string(days) + (days == 1 ? " day ago" : " days ago");
}

int64_t SyncStatus::msSinceSync(int64_t nowMs) const { return lastFinishedMs_ < 0 ? INT64_MAX : nowMs - lastFinishedMs_; }

void SyncStatus::drawIndicator(cairo_t* cr, Rect r) const {
    fillRect(cr, r, 255);
    const double cx = r.x + r.w / 2.0, cy = r.y + r.h / 2.0;
    if (syncing()) {
        // A pale ring with a short arc of ink: activity without animating (each frame would be a refresh).
        cairo_save(cr);
        iconPen(cr, 200);
        cairo_arc(cr, cx, cy, 15.5, 0, 2 * M_PI);
        cairo_stroke(cr);
        iconPen(cr, theme::kInk);
        cairo_arc(cr, cx, cy, 15.5, -M_PI / 2, M_PI / 6);
        cairo_stroke(cr);
        cairo_restore(cr);
    } else {
        syncIcon(cr, cx, cy, theme::kSecondary);
    }
    if (hasError()) {
        // A small "!" badge to the lower right, clear of the arrow.
        const int bx = static_cast<int>(cx) + 16, by = static_cast<int>(cy) + 10;
        gray(cr, 255);
        cairo_arc(cr, bx + 14, by + 14, 17, 0, 2 * M_PI);
        cairo_fill(cr);
        gray(cr, theme::kInk);
        cairo_arc(cr, bx + 14, by + 14, 14, 0, 2 * M_PI);
        cairo_fill(cr);
        centredText(cr, "!", {theme::kSans, 6, 700, false, 255}, {bx, by, 28, 28});
    }
}

}  // namespace zk
