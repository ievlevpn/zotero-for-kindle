#include "platform/kindle/wet_ink.h"

#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cerrno>
#include <cstring>
#include <ctime>

#include "core/log.h"
#include "plugins/safe_mode.h"

namespace zk {

namespace {

constexpr key_t kSemKey = 0x537a70;    // 13 semaphores, owned by WetInkHandler
constexpr key_t kQueueKey = 0x537a6f;  // messages to the handler (and its type 15 replies)
constexpr int kSemCount = 13;

// Semaphores: client -> handler.
constexpr int kWake = 0, kConnect = 2, kDisconnect = 4, kStrokeDone = 6, kContextDone = 9, kMessages = 10;
// Handler -> client.
constexpr int kNews = 1, kConnected = 3, kStroke = 5, kContext = 8, kIdle = 11;

// Messages (queue mtype).
constexpr long kSetMode = 1, kSetCanvas = 6, kSetWindow = 7, kSetParam = 8, kSetScale = 9, kReply = 15;
constexpr uint8_t kModePen = 0x00, kModeDisabled = 0x0a, kModeOff = 0x0b;

// Exists while this app holds a session: after a crash, forceOff acts only if it's still there
// (the firmware's reader keeps a session of its own, which a blind disconnect would end).
constexpr const char* kSessionMark = "/tmp/zk-wet-ink-session";

// The live session, for emergencyOff (-1: none).
volatile sig_atomic_t gSem = -1, gQueue = -1;

void onFatalSignal(int sig) {
    WetInk::emergencyOff();
    // Ended by the system (not a crash): the safe-mode start counts as good, as in main.cpp's handler.
    if (sig == SIGTERM || sig == SIGINT || sig == SIGHUP) zk::confirmSafeModeStartFromSignal();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

}  // namespace

namespace {

// Turns the handler off and ends the session: semop and msgsnd only (async-signal-safe).
// Strokes the handler is waiting on are acknowledged first, so it isn't left waiting for them.
void offAndDisconnect(int sem, int queue) {
    auto op = [sem](int num, int delta) {
        sembuf b{static_cast<unsigned short>(num), static_cast<short>(delta), IPC_NOWAIT};
        return semop(sem, &b, 1) == 0;
    };
    while (op(kStroke, -1)) op(kStrokeDone, 1);
    while (op(kContext, -1)) op(kContextDone, 1);
    struct {
        long type;
        unsigned char mode;
    } m{kSetMode, kModeOff};
    msgsnd(queue, &m, 1, IPC_NOWAIT);
    for (int num : {kMessages, kWake, kDisconnect, kWake}) op(num, 1);
}

}  // namespace

void WetInk::emergencyOff() {
    const int sem = gSem, queue = gQueue;
    if (sem < 0 || queue < 0) return;
    gSem = gQueue = -1;
    offAndDisconnect(sem, queue);
    unlink(kSessionMark);
}

void WetInk::forceOff() {
    if (access(kSessionMark, F_OK) != 0) return;  // ended cleanly (or never connected)
    const int sem = semget(kSemKey, kSemCount, 0666);
    const int queue = msgget(kQueueKey, 0666);
    if (sem >= 0 && queue >= 0) offAndDisconnect(sem, queue);
    unlink(kSessionMark);
    log(LogLevel::Info, "wet ink: turned off after an unclean exit");
}

std::unique_ptr<WetInk> WetInk::open() {
    const int sem = semget(kSemKey, kSemCount, 0666);
    const int queue = msgget(kQueueKey, 0666);
    if (sem < 0 || queue < 0) return nullptr;
    return std::unique_ptr<WetInk>(new WetInk(sem, queue));
}

WetInk::~WetInk() { disconnect(); }

bool WetInk::post(int num, int delta) {
    sembuf op{static_cast<unsigned short>(num), static_cast<short>(delta), IPC_NOWAIT};
    return semop(sem_, &op, 1) == 0;
}

bool WetInk::take(int num, int timeoutMs) {
    sembuf op{static_cast<unsigned short>(num), -1, static_cast<short>(timeoutMs == 0 ? IPC_NOWAIT : 0)};
    if (timeoutMs == 0) return semop(sem_, &op, 1) == 0;
    if (timeoutMs < 0) {
        while (semop(sem_, &op, 1) != 0) {
            if (errno != EINTR || stop_) return false;
        }
        return true;
    }
    timespec ts{timeoutMs / 1000, (timeoutMs % 1000) * 1000000L};
    return semtimedop(sem_, &op, 1, &ts) == 0;
}

bool WetInk::send(long type, const void* data, size_t n) {
    struct {
        long type;
        unsigned char data[64];
    } m{};
    m.type = type;
    std::memcpy(m.data, data, n);
    if (msgsnd(queue_, &m, n, IPC_NOWAIT) == 0) {
        sendFailing_ = false;
        return true;
    }
    if (!sendFailing_) log(LogLevel::Warn, "wet ink: message %ld: %s", type, std::strerror(errno));
    sendFailing_ = true;
    return false;
}

bool WetInk::sendMode(uint8_t m) {
    const bool ok = send(kSetMode, &m, 1);
    post(kMessages, 1);
    post(kWake, 1);
    return ok;
}

// The handler answers within milliseconds (seen 2026-11-07). If it doesn't, everything posted
// is taken back: SysV semaphores outlive the app, and a stray post would act on a later session.
bool WetInk::handshake() {
    post(kConnect, 1);
    post(kWake, 1);
    if (take(kConnected, 500)) return true;
    take(kConnect, 0);
    take(kWake, 0);
    return false;
}

bool WetInk::connect(unsigned long window, int canvasW, int canvasH) {
    if (connected_) disconnect();
    // No retry with a disconnect: the open session may be the firmware notebook's own.
    if (!handshake()) {
        log(LogLevel::Warn, "wet ink: the handler did not answer");
        return false;
    }
    connected_ = true;
    if (const int fd = ::open(kSessionMark, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644); fd >= 0) ::close(fd);
    gSem = sem_;
    gQueue = queue_;
    for (int sig : {SIGTERM, SIGINT, SIGHUP, SIGSEGV, SIGABRT, SIGBUS}) std::signal(sig, onFatalSignal);
    stop_ = false;
    acker_ = std::thread([this] { ackLoop(); });

    // The notebook's setup, in its order: disabled while configuring, window, thickness, canvas,
    // scale; the caller then picks the mode.
    uint8_t disabled = kModeDisabled;
    send(kSetMode, &disabled, 1);
    const uint32_t id = static_cast<uint32_t>(window);
    send(kSetWindow, &id, 4);
    unsigned char thickness[5] = {0};
    std::memcpy(thickness + 1, &thickness_, 4);
    send(kSetParam, thickness, 5);
    const uint16_t canvas[4] = {0, 0, static_cast<uint16_t>(canvasW), static_cast<uint16_t>(canvasH)};
    send(kSetCanvas, canvas, 8);
    const float scale[2] = {1.0f, 1.0f};
    send(kSetScale, scale, 8);
    post(kMessages, 1);
    post(kWake, 1);
    mode_ = Mode::Paused;
    penActive_.store(false, std::memory_order_release);
    log(LogLevel::Info, "wet ink: connected, window 0x%lx, canvas %dx%d", window, canvasW, canvasH);
    return true;
}

void WetInk::setThickness(float t) {
    if (connected_ && std::abs(t - thickness_) < 1e-3f) return;
    thickness_ = t;
    if (!connected_) return;
    unsigned char m[5] = {0};  // index 0: the pen
    std::memcpy(m + 1, &t, 4);
    send(kSetParam, m, 5);
    post(kMessages, 1);
    post(kWake, 1);
}

void WetInk::setCanvas(int w, int h) { setCanvasRect(0, 0, w, h); }

void WetInk::setCanvasRect(int x, int y, int w, int h) {
    if (!connected_) return;
    const uint16_t canvas[4] = {static_cast<uint16_t>(std::max(0, x)), static_cast<uint16_t>(std::max(0, y)),
                                static_cast<uint16_t>(std::max(0, w)), static_cast<uint16_t>(std::max(0, h))};
    send(kSetCanvas, canvas, 8);
    post(kMessages, 1);
    post(kWake, 1);
    log(LogLevel::Debug, "wet ink: canvas %d,%d %dx%d", x, y, w, h);
}

bool WetInk::setMode(Mode m) {
    if (!connected_) return false;
    if (m == mode_) return true;
    if (!sendMode(m == Mode::Pen ? kModePen : kModeDisabled)) return false;
    mode_ = m;
    const bool active = m == Mode::Pen;
    penActive_.store(active, std::memory_order_release);
    if (active) post(kNews, 1);  // wake ackLoop out of indefinite paused sleep
    return true;
}

void WetInk::disconnect() {
    if (!connected_) return;
    gSem = gQueue = -1;
    unlink(kSessionMark);
    // Stop acker_ first, then drain any pending stroke/context semaphores before disconnecting
    // so WetInkHandler is never left blocked waiting on an unacknowledged stroke.
    stop_ = true;
    post(kNews, 1);  // the ack thread waits on it: this is its wake to stop
    if (acker_.joinable()) acker_.join();
    take(kNews, 0);  // ours, if a news of the handler's woke it first (semaphores outlive the app)
    while (take(kStroke, 0)) post(kStrokeDone, 1);
    while (take(kContext, 0)) post(kContextDone, 1);
    sendMode(kModeOff);
    post(kDisconnect, 1);
    post(kWake, 1);
    connected_ = false;
    log(LogLevel::Info, "wet ink: disconnected");
}

// The handler waits for each stroke (and stroke context) to be taken before it moves on; we don't
// need its copy (the app reads the pen itself), so every one is acknowledged at once.
// The thread sleeps on the handler's news (sem 1); disconnect() posts one to stop it. It used to
// wake every 200 ms, 5 times a second for the whole session, the background included. News is
// recorded only at connect (sem 8, then sem 1: docs/scribe-pen.md); whether each stroke brings one
// is unchecked, so the wait is at most kAckMaxMs: a stroke without news waits that long for its
// ack (the handler's line pauses), and the first such is logged, to tell on a Scribe.
void WetInk::ackLoop() {
    constexpr int kAckMaxMs = 1000;
    struct {
        long type;
        unsigned char data[512];
    } reply;
    bool warned = false;
    while (!stop_) {
        const bool active = penActive_.load(std::memory_order_acquire);
        const bool news = take(kNews, active ? kAckMaxMs : -1);
        if (stop_) break;
        int acked = 0;
        while (take(kStroke, 0)) {
            post(kStrokeDone, 1);
            post(kWake, 1);
            ++acked;
        }
        while (take(kContext, 0)) {
            post(kContextDone, 1);
            post(kWake, 1);
            ++acked;
        }
        if (!news && acked && !warned) {
            warned = true;
            log(LogLevel::Warn, "wet ink: a stroke came without news; acknowledged late");
        }
        while (take(kIdle, 0)) {
        }
        while (take(kConnected, 0)) {
        }
        // Its brush-parameter replies would otherwise fill the queue.
        while (msgrcv(queue_, &reply, sizeof reply.data, kReply, IPC_NOWAIT | MSG_NOERROR) >= 0) {
        }
    }
}

}  // namespace zk
