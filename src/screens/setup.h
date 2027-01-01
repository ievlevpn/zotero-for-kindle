#pragma once
// First-run Setup (spec §7.7): pair with a phone (QR code) or computer (short LAN URL + 6-char
// code) over local Wi-Fi, or type an API key directly on the Kindle (with optional collapsible
// WebDAV fields). The user's numeric Zotero ID is resolved automatically from /keys/current.
// A config.json dropped over USB prefills Manual mode so Connect checks it with one tap.
// The same screen adds an account and updates an existing account's key.

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "net/http.h"
#include "net/pair_server.h"
#include "screens/screen.h"
#include "sync/config.h"
#include "ui/qr.h"
#include "ui/text_field.h"

namespace zk {

// The checks behind Connect; ErrorKind::None when everything works. Resolves `c.userId` from
// Zotero when `c.userId <= 0`; verifies ownership when `c.userId > 0`. `name`: the key's Zotero
// username (or display name).
UserError checkAccount(Http&, Config& c, std::string* name = nullptr);
UserError checkAccount(Http&, const Config& c, std::string* name = nullptr);

// Only whose the key is: ErrorKind::None when Zotero says it is `c.userId`'s (details "userID
// mismatch" when another user's; the key's other rights aren't asked).
UserError checkKeyOwner(Http&, const Config& c);

struct SetupPurpose {
    enum class Kind { First, Add, Update };
    Kind kind = Kind::First;
    int64_t userId = 0;  // Update: the account's
    std::string name;    // Update: the account's
    // Add: the name of the account on this Kindle with this user ID ("" when there is none).
    std::function<std::string(int64_t userId)> present;
    // First: the key is also written to config.json (a first setup, which the account layout takes
    // in); not after the last account was removed (the account list is there).
    bool keepsConfigFile = true;
    // Start the temporary local Wi-Fi pairing server when Setup is shown.
    bool enablePairServer = false;
};

class SetupScreen final : public Screen {
public:
    enum class Mode { Pair, Manual };

    using Checker = std::function<UserError(Config&, std::string* name)>;
    using Connected = std::function<void(const Config&, Nav&)>;

    // Manual fields: 0 = API key, 1 = WebDAV URL, 2 = WebDAV user, 3 = WebDAV password.
    static constexpr int kFields = 4;

    SetupScreen(Config initial, bool imported, std::string configDir, Checker, Connected, bool canGoBack = false);
    SetupScreen(Config initial, bool imported, std::string configDir, std::function<UserError(const Config&)>, Connected,
                bool canGoBack = false);
    ~SetupScreen() override;

    void setPurpose(SetupPurpose p);
    const SetupPurpose& purpose() const { return purpose_; }

    // Deterministic preview QR for screenshots and golden tests (no real socket opened).
    void setPreviewPair(std::string baseUrl, std::string qrUrl, std::string code);

    void onShow(Nav&) override;
    void onHide(Nav&) override;
    void draw(Canvas&) override;
    void onGesture(const Gesture&, Nav&) override;
    void onKey(const KeyEvent&, Nav&) override;
    void onTick(Nav&) override;
    bool dragsAtOnceFrom(Point at) const override;
    bool showsTabBar() const override { return false; }

    Mode mode() const { return mode_; }
    bool webdavExpanded() const { return webdavOpen_; }
    Config config() const;
    std::string shownValue(int field) const;  // masks API key (when unfocused) and password
    const std::optional<UserError>& error() const { return error_; }
    bool checking() const { return checking_; }
    bool pairingActive() const { return pair_.running() || previewPair_; }

    // Layout geometry (all computed against current metrics() so PW5 and Scribe both stay crisp).
    Rect fieldRect(int i) const;
    Rect webdavToggleRect() const;
    Rect connectRect() const;
    Rect switchModeRect() const;
    Rect qrCardRect() const;
    static Rect closeRect();  // shown only without a back button: closes Zotero

private:
    UserError validateCandidate(Config& c, std::string* nameOut) const;
    void finishConnected(const Config& c, Nav& nav);
    void startPairingIfNeeded();
    void stopPairing();
    void connect(Nav&);

    TextField fields_[kFields];
    int64_t initialUserId_ = 0;
    std::string initialWebdavUrl_;
    std::string initialWebdavCaBundle_;
    std::string initialWebdavPinnedPubkey_;
    bool imported_ = false;
    std::string configDir_;
    Checker checker_;
    Connected connected_;
    Mode mode_ = Mode::Manual;
    bool webdavOpen_ = false;
    int focus_ = -1;
    bool checking_ = false;
    bool canGoBack_ = false;
    bool shown_ = false;

    // Temporary local Wi-Fi pairing server (active only while Setup is visible).
    PairServer pair_;
    std::optional<QrCode> qr_;
    std::string pairBaseUrl_;
    std::string pairCode_;
    bool previewPair_ = false;
    int64_t lastIpRetryMs_ = 0;

    // Manual Connect runs on a detached thread; leaving the screen never waits for the network.
    struct Check {
        std::mutex mutex;
        bool done = false;
        UserError result;
        Config resolved;
    };
    std::shared_ptr<Check> pending_;
    std::optional<UserError> error_;
    SetupPurpose purpose_;
};

}  // namespace zk
