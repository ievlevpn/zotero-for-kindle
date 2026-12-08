#include "platform/keyboard.h"

#include <dlfcn.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/log.h"

namespace zk {

namespace {

constexpr const char* kServiceName = "org.zotero.kindle";
constexpr const char* kHwrdPath = "/usr/bin/hwrd";
constexpr const char* kHwrLibPath = "/usr/lib/libKindleHWRCanvasShared.so";
constexpr const char* kHwrProps[] = {
    "keyboardCommit",
    "keyboardDelete",
    "keyboardReplace",
    "keyboardSetPreeditString",
};

// Runtime ABI for Amazon's liblipc.so (loaded via dlopen so there is no compile-time link).
using LipcHandle = void*;
using LipcCode = int;
constexpr LipcCode kLipcOk = 0;
using LipcPropCallback = LipcCode (*)(LipcHandle, const char*, void*, void*);

using LipcOpenFn = LipcHandle (*)(const char*);
using LipcCloseFn = void (*)(LipcHandle);
using LipcRegisterStringPropFn = LipcCode (*)(LipcHandle, const char*, LipcPropCallback, LipcPropCallback, void*);
using LipcUnregisterPropFn = LipcCode (*)(LipcHandle, const char*, void**);
using LipcGetErrorStringFn = const char* (*)(LipcCode);
using GMainContextIterationFn = int (*)(void*, int);

class KindleHwrReceiver final : public HwrReceiver {
public:
    ~KindleHwrReceiver() override { stop(); }

    bool start(Sink onProperty) override {
        stop();
        // Native LIPC IME/HWR mode (:abc:1) suppresses standard X11 KeyPress events on Scribe;
        // keep plain X11 keyboard (:abc:0) as the reliable default unless ZK_HWR=1 is explicitly set.
        const char* on = std::getenv("ZK_HWR");
        if (!on || std::strcmp(on, "1") != 0) return false;
        // Only touch liblipc on Kindles that ship Amazon's on-device HWR stack (newer Scribes).
        if (::access(kHwrdPath, X_OK) != 0 || ::access(kHwrLibPath, R_OK) != 0) return false;

        dl_ = ::dlopen("liblipc.so", RTLD_LAZY);
        if (!dl_) dl_ = ::dlopen("liblipc.so.1", RTLD_LAZY);
        if (!dl_) {
            log(LogLevel::Warn, "keyboard: HWR detected but dlopen(liblipc.so) failed (%s); falling back to plain keyboard",
                ::dlerror() ? ::dlerror() : "unknown");
            return false;
        }

        lipcOpen_ = reinterpret_cast<LipcOpenFn>(::dlsym(dl_, "LipcOpen"));
        lipcClose_ = reinterpret_cast<LipcCloseFn>(::dlsym(dl_, "LipcClose"));
        lipcRegisterString_ = reinterpret_cast<LipcRegisterStringPropFn>(::dlsym(dl_, "LipcRegisterStringProperty"));
        lipcUnregister_ = reinterpret_cast<LipcUnregisterPropFn>(::dlsym(dl_, "LipcUnregisterProperty"));
        lipcErrorString_ = reinterpret_cast<LipcGetErrorStringFn>(::dlsym(dl_, "LipcGetErrorString"));
        gMainIter_ = reinterpret_cast<GMainContextIterationFn>(::dlsym(RTLD_DEFAULT, "g_main_context_iteration"));
        if (!lipcOpen_ || !lipcClose_ || !lipcRegisterString_) {
            log(LogLevel::Warn, "keyboard: liblipc.so missing required symbols; falling back to plain keyboard");
            cleanup();
            return false;
        }

        sink_ = std::move(onProperty);
        alive_.store(true, std::memory_order_release);
        lipc_ = lipcOpen_(kServiceName);
        if (!lipc_) {
            log(LogLevel::Warn, "keyboard: LipcOpen(%s) failed; falling back to plain keyboard", kServiceName);
            cleanup();
            return false;
        }

        for (const char* prop : kHwrProps) {
            const LipcCode rc = lipcRegisterString_(lipc_, prop, nullptr, &KindleHwrReceiver::onStringProperty, this);
            if (rc != kLipcOk) {
                const char* err = lipcErrorString_ ? lipcErrorString_(rc) : "error";
                log(LogLevel::Warn, "keyboard: LipcRegisterStringProperty(%s) failed (%d: %s); falling back to plain keyboard",
                    prop, rc, err ? err : "error");
                cleanup();
                return false;
            }
            registered_.push_back(prop);
        }

        log(LogLevel::Info, "keyboard: HWR enabled (%s registered via liblipc)", kServiceName);
        return true;
    }

    void poll() override {
        if (!gMainIter_ || !lipc_) return;
        for (int i = 0; i < 16 && gMainIter_(nullptr, 0); ++i) {
        }
    }

    void stop() override { cleanup(); }

private:
    static LipcCode onStringProperty(LipcHandle /*lipc*/, const char* property, void* value, void* data) {
        auto* self = static_cast<KindleHwrReceiver*>(data);
        if (!self || !self->alive_.load(std::memory_order_acquire) || !property) return kLipcOk;
        const char* str = value ? static_cast<const char*>(value) : "";
        if (self->sink_) self->sink_(property, str);
        return kLipcOk;
    }

    void cleanup() {
        alive_.store(false, std::memory_order_release);
        if (lipc_) {
            if (lipcUnregister_) {
                for (const char* prop : registered_) lipcUnregister_(lipc_, prop, nullptr);
            }
            registered_.clear();
            if (lipcClose_) lipcClose_(lipc_);
            lipc_ = nullptr;
        }
        registered_.clear();
        if (dl_) {
            ::dlclose(dl_);
            dl_ = nullptr;
        }
        lipcOpen_ = nullptr;
        lipcClose_ = nullptr;
        lipcRegisterString_ = nullptr;
        lipcUnregister_ = nullptr;
        lipcErrorString_ = nullptr;
        gMainIter_ = nullptr;
        sink_ = nullptr;
    }

    void* dl_ = nullptr;
    LipcHandle lipc_ = nullptr;
    LipcOpenFn lipcOpen_ = nullptr;
    LipcCloseFn lipcClose_ = nullptr;
    LipcRegisterStringPropFn lipcRegisterString_ = nullptr;
    LipcUnregisterPropFn lipcUnregister_ = nullptr;
    LipcGetErrorStringFn lipcErrorString_ = nullptr;
    GMainContextIterationFn gMainIter_ = nullptr;
    std::vector<const char*> registered_;
    Sink sink_;
    std::atomic<bool> alive_{false};
};

}  // namespace

std::unique_ptr<Keyboard> makeKeyboard(Lipc& lipc) {
    return makeLipcKeyboard(lipc, std::make_unique<KindleHwrReceiver>());
}

}  // namespace zk
