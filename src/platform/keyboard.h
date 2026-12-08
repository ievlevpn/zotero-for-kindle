#pragma once
// The on-screen keyboard. On the Kindle it is the system keyboard, driven over lipc (spike S3);
// plain keys arrive as X key events, and on Scribes with on-device HWR (hwrd + MyScript), cursive
// handwriting commits/deletes/replaces arrive over LIPC on org.zotero.kindle. On the desktop it
// is the real keyboard.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/geometry.h"
#include "platform/device_profile.h"
#include "platform/input.h"
#include "platform/lipc.h"
#include "ui/metrics.h"

namespace zk {

// Plain (:abc:0) disables prediction/IME/HWR (API keys, passwords, URLs).
// Handwriting (:abc:1 when supported at runtime) enables Amazon's HWRCanvasKeyboard on newer Scribes.
enum class KeyboardMode { Plain, Handwriting };

class Keyboard {
public:
    virtual ~Keyboard() = default;
    virtual void show() = 0;
    virtual void show(KeyboardMode /*mode*/) { show(); }
    virtual void hide() = 0;
    virtual Rect bounds() const = 0;  // window coordinates; empty while hidden
    virtual bool supportsHandwriting() const { return false; }
    virtual bool handwritingActive() const { return false; }
    // Drains out-of-band key events delivered by the keyboard (Kindle HWR/IME over LIPC).
    virtual void pollEvents(std::vector<KeyEvent>& /*out*/) {}
    virtual bool hasPendingEvents() const { return false; }
};

// Runtime receiver for Kindle LIPC IME/HWR string properties (implemented via dlopen("liblipc.so") on Kindle).
class HwrReceiver {
public:
    using Sink = std::function<void(const std::string& property, const std::string& value)>;
    virtual ~HwrReceiver() = default;
    // Returns true iff HWR binaries are present and org.zotero.kindle + its properties are registered.
    virtual bool start(Sink onProperty) = 0;
    virtual void poll() {}
    virtual void stop() = 0;
};

std::unique_ptr<Keyboard> makeKeyboard(Lipc&);

// LIPC-backed Kindle keyboard (with optional HWR receiver); exposed here so desktop unit tests
// can exercise fallback, mode switching, and thread-safe event queuing directly.
std::unique_ptr<Keyboard> makeLipcKeyboard(Lipc&, std::unique_ptr<HwrReceiver> hwr = nullptr);

// Argument for com.lab126.keyboard "open": ":abc:1" only when Handwriting is requested and HWR is ready.
std::string keyboardOpenArg(KeyboardMode mode, bool hwrAvailable);

// Parsers for Amazon com.lab126.keyboard LIPC IME/HWR string property callbacks.
std::optional<KeyEvent> parseKeyboardCommit(const std::string& value);
std::optional<KeyEvent> parseKeyboardDelete(const std::string& value);
std::optional<KeyEvent> parseKeyboardReplace(const std::string& value);
std::optional<KeyEvent> parseKeyboardProperty(const std::string& property, const std::string& value);

// lipc "x:y:w:h" in screen coordinates -> window rect (window top at `windowTop`); empty if malformed.
// `scale`: screen pixels per app pixel when the screen isn't 300 ppi (ScaledDisplay).
Rect parseKeyboardBounds(const std::string& lipcValue, int windowTop, double scale = 1.0);

// Where the keyboard is when lipc doesn't say: the device's keyboard height at the window's
// bottom, full width; the lower half on a device whose keyboard we haven't measured.
Rect keyboardFallback(const Metrics&, const DeviceProfile&);

}  // namespace zk
