#include "screens/setup.h"

#include <algorithm>
#include <thread>

#include "core/wake.h"
#include "sync/webdav.h"
#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/text_edit.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include "zotero/api.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }

const char* kLabels[SetupScreen::kFields] = {
    "Zotero API key",
    "WebDAV URL",
    "WebDAV user",
    "WebDAV password",
};

std::string trimStr(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

}  // namespace

UserError checkAccount(Http& http, Config& c, std::string* name) {
    if (c.apiKey.empty())
        return {ErrorKind::Other, "Enter your Zotero API key (zotero.org/settings/keys).", "missing apiKey"};
    ZoteroApi api(http, c.userId, c.apiKey);
    api.setSleeper([](int) {});
    UserError err;
    auto key = api.keyInfo(&err);
    if (!key) return err;
    if (key->userId <= 0)
        return {ErrorKind::ApiKeyRejected, "Zotero didn't return a user ID for this key.", "missing userID"};
    if (name) *name = key->username.empty() ? key->displayName : key->username;
    if (!key->canRead) return {ErrorKind::ApiKeyRejected, "This API key can't read your library.", "access.user.library false"};
    if (c.userId > 0 && key->userId != c.userId)
        return {ErrorKind::ApiKeyRejected,
                "This API key belongs to another Zotero user (ID " + std::to_string(key->userId) + ").", "userID mismatch"};
    if (c.userId <= 0) c.userId = key->userId;
    if (!c.webdavUrl.empty()) {
        WebDav dav(http, c.webdavUrl, c.webdavUser, c.webdavPassword, WebDavTls{c.webdavCaBundle, c.webdavPinnedPubkey});
        if (!dav.check(&err)) return err;
    } else if (!key->canReadFiles) {  // books come from Zotero storage
        return {ErrorKind::ApiKeyRejected,
                "This API key can't download files. Allow file access for it at zotero.org/settings/keys, or set up WebDAV.",
                "access.user.files false"};
    }
    return {};
}

UserError checkAccount(Http& http, const Config& c, std::string* name) {
    Config copy = c;
    return checkAccount(http, copy, name);
}

UserError checkKeyOwner(Http& http, const Config& c) {
    ZoteroApi api(http, c.userId, c.apiKey);
    api.setSleeper([](int) {});
    UserError err;
    auto key = api.keyInfo(&err);
    if (!key) return err;
    if (key->userId != c.userId)
        return {ErrorKind::ApiKeyRejected, "This API key belongs to another Zotero user.", "userID mismatch"};
    return {};
}

SetupScreen::SetupScreen(Config initial, bool imported, std::string configDir, Checker checker, Connected connected,
                         bool canGoBack)
    : initialUserId_(initial.userId), initialWebdavUrl_(initial.webdavUrl),
      initialWebdavCaBundle_(initial.webdavCaBundle), initialWebdavPinnedPubkey_(initial.webdavPinnedPubkey),
      imported_(imported), configDir_(std::move(configDir)),
      checker_(std::move(checker)), connected_(std::move(connected)), canGoBack_(canGoBack) {
    fields_[0].setText(initial.apiKey);
    fields_[1].setText(initial.webdavUrl);
    fields_[2].setText(initial.webdavUser);
    fields_[3].setText(initial.webdavPassword);
    webdavOpen_ = !initial.webdavUrl.empty() || !initial.webdavUser.empty() || !initial.webdavPassword.empty();
    mode_ = Mode::Manual;
}

SetupScreen::SetupScreen(Config initial, bool imported, std::string configDir,
                         std::function<UserError(const Config&)> legacyChecker, Connected connected, bool canGoBack)
    : SetupScreen(
          std::move(initial), imported, std::move(configDir),
          [fn = std::move(legacyChecker)](Config& c, std::string*) { return fn ? fn(c) : UserError{}; },
          std::move(connected), canGoBack) {}

SetupScreen::~SetupScreen() { stopPairing(); }

void SetupScreen::setPurpose(SetupPurpose p) {
    purpose_ = std::move(p);
    if (purpose_.kind == SetupPurpose::Kind::Update && purpose_.userId > 0) initialUserId_ = purpose_.userId;
    if (purpose_.enablePairServer && !imported_ && fields_[0].text().empty()) {
        mode_ = Mode::Pair;
    }
}

void SetupScreen::setPreviewPair(std::string baseUrl, std::string qrUrl, std::string code) {
    previewPair_ = true;
    pairBaseUrl_ = std::move(baseUrl);
    pairCode_ = std::move(code);
    qr_ = encodeQr(qrUrl);
    mode_ = Mode::Pair;
}

void SetupScreen::startPairingIfNeeded() {
    if (previewPair_ || !purpose_.enablePairServer || pair_.running()) return;
    PairServer::Options opts;
    using Kind = SetupPurpose::Kind;
    opts.title = purpose_.kind == Kind::Add ? "Add a Zotero account"
               : purpose_.kind == Kind::Update ? "Update Zotero key"
                                               : "Set up Zotero";
    if (purpose_.kind == Kind::Update && !purpose_.name.empty()) {
        opts.subtitle = "Update the API key or WebDAV settings for " + purpose_.name + ".";
    }
    auto check = [this](Config& c, std::string* nameOut) { return validateCandidate(c, nameOut); };
    if (pair_.start(std::move(opts), std::move(check), [] { wakeUi(); })) {
        pairBaseUrl_ = pair_.baseUrl();
        pairCode_ = pair_.displayCode();
        qr_ = encodeQr(pair_.qrUrl());
    } else {
        pairBaseUrl_.clear();
        pairCode_.clear();
        qr_.reset();
    }
}

void SetupScreen::stopPairing() {
    pair_.stop();
    if (!previewPair_) {
        pairBaseUrl_.clear();
        pairCode_.clear();
        qr_.reset();
    }
}

void SetupScreen::onShow(Nav& nav) {
    shown_ = true;
    lastIpRetryMs_ = nav.nowMs();
    if (purpose_.enablePairServer) startPairingIfNeeded();
}

void SetupScreen::onHide(Nav& nav) {
    shown_ = false;
    nav.keyboard().hide();
    focus_ = -1;
    stopPairing();
}

Rect SetupScreen::closeRect() { return {W() - kMargin - 80, 34, 80, 96}; }

Rect SetupScreen::qrCardRect() const {
    const int contentW = W() - 2 * kMargin;
    const int cardW = std::min(contentW, 740);
    const int topY = kHeaderH + 148;
    const int bottomReserve = 310;
    const int cardH = std::clamp(H() - topY - bottomReserve, 520, 900);
    return {(W() - cardW) / 2, topY, cardW, cardH};
}

Rect SetupScreen::fieldRect(int i) const {
    if (i == 0) return {kMargin, kHeaderH + 158, W() - 2 * kMargin, 88};
    // WebDAV fields (1..3) sit cleanly beneath the collapsible WebDAV toggle row.
    const int baseY = webdavToggleRect().y + webdavToggleRect().h + 52;
    constexpr int step = 136;
    return {kMargin, baseY + (i - 1) * step, W() - 2 * kMargin, 84};
}

Rect SetupScreen::webdavToggleRect() const {
    const Rect keyR = fieldRect(0);
    return {kMargin, keyR.y + keyR.h + 26, W() - 2 * kMargin, 68};
}

Rect SetupScreen::connectRect() const {
    if (webdavOpen_) {
        const Rect last = fieldRect(3);
        return {kMargin, last.y + last.h + 28, W() - 2 * kMargin, 96};
    }
    const Rect tog = webdavToggleRect();
    return {kMargin, tog.y + tog.h + 28, W() - 2 * kMargin, 100};
}

Rect SetupScreen::switchModeRect() const {
    if (mode_ == Mode::Pair) {
        return {kMargin, H() - 208, W() - 2 * kMargin, 84};
    }
    const Rect conn = connectRect();
    return {kMargin, conn.y + conn.h + 20, W() - 2 * kMargin, 78};
}

Config SetupScreen::config() const {
    Config c;
    c.userId = purpose_.kind == SetupPurpose::Kind::Update && purpose_.userId > 0 ? purpose_.userId : initialUserId_;
    c.apiKey = trimStr(fields_[0].text());
    if (webdavOpen_) {
        c.webdavUrl = trimStr(fields_[1].text());
        c.webdavUser = trimStr(fields_[2].text());
        c.webdavPassword = fields_[3].text();
        if (!c.webdavUrl.empty() && hostOf(c.webdavUrl) == hostOf(initialWebdavUrl_)) {
            c.webdavCaBundle = initialWebdavCaBundle_;
            c.webdavPinnedPubkey = initialWebdavPinnedPubkey_;
        }
    }
    return c;
}

std::string SetupScreen::shownValue(int i) const {
    if (i < 0 || i >= kFields) return {};
    if (i == 0 && focus_ != 0 && fields_[0].text().size() > 4) {  // API key: only its end unless editing
        const std::string& k = fields_[0].text();
        return std::string("••••••••••••") + k.substr(k.size() - 4);
    }
    if (i != 3) return fields_[i].text();
    std::string dots;
    for (size_t n = 0; n < fields_[3].text().size(); ++n)
        if ((static_cast<unsigned char>(fields_[3].text()[n]) & 0xC0) != 0x80) dots += "•";
    return dots;
}

namespace {

UserError runValidation(const SetupScreen::Checker& checker, const SetupPurpose& purpose, Config& c, std::string* nameOut) {
    if (purpose.kind == SetupPurpose::Kind::Update && purpose.userId > 0 && c.userId <= 0) {
        c.userId = purpose.userId;
    }
    if (purpose.kind == SetupPurpose::Kind::Add && purpose.present && c.userId > 0) {
        if (const std::string name = purpose.present(c.userId); !name.empty()) {
            return UserError{ErrorKind::Other, name + " is already on this Kindle", "user already present"};
        }
    }
    if (purpose.kind == SetupPurpose::Kind::Update && purpose.userId > 0 && c.userId > 0 && c.userId != purpose.userId) {
        return UserError{ErrorKind::Other, "This key is for another account — use Add account", "another user"};
    }
    UserError err = checker ? checker(c, nameOut) : UserError{};
    if (err.kind != ErrorKind::None) {
        if (purpose.kind == SetupPurpose::Kind::Update && err.details == "userID mismatch") {
            err.message = "This key is for another account — use Add account";
        }
        return err;
    }
    if (purpose.kind == SetupPurpose::Kind::Add && purpose.present && c.userId > 0) {
        if (const std::string name = purpose.present(c.userId); !name.empty()) {
            return UserError{ErrorKind::Other, name + " is already on this Kindle", "user already present"};
        }
    }
    if (purpose.kind == SetupPurpose::Kind::Update && purpose.userId > 0 && c.userId > 0 && c.userId != purpose.userId) {
        return UserError{ErrorKind::Other, "This key is for another account — use Add account", "another user"};
    }
    return {};
}

}  // namespace

UserError SetupScreen::validateCandidate(Config& c, std::string* nameOut) const {
    return runValidation(checker_, purpose_, c, nameOut);
}

void SetupScreen::finishConnected(const Config& c, Nav& nav) {
    stopPairing();
    if (purpose_.kind == SetupPurpose::Kind::First && purpose_.keepsConfigFile && !saveConfig(configDir_, c)) {
        error_ = UserError{ErrorKind::DiskFull, "Can't save the settings on the Kindle.", configDir_};
        mode_ = Mode::Manual;
        nav.redrawAll(Waveform::Quality);
        return;
    }
    if (connected_) connected_(c, nav);
}

void SetupScreen::connect(Nav& nav) {
    if (checking_) return;
    nav.keyboard().hide();
    focus_ = -1;
    error_.reset();
    Config c = config();
    // Immediate pre-network checks when userId is already known.
    if (purpose_.kind == SetupPurpose::Kind::Add && purpose_.present && c.userId > 0) {
        if (const std::string name = purpose_.present(c.userId); !name.empty()) {
            error_ = UserError{ErrorKind::Other, name + " is already on this Kindle", "user already present"};
            nav.redrawAll(Waveform::Quality);
            return;
        }
    }
    if (purpose_.kind == SetupPurpose::Kind::Update && purpose_.userId > 0 && c.userId > 0 && c.userId != purpose_.userId) {
        error_ = UserError{ErrorKind::Other, "This key is for another account — use Add account", "another user"};
        nav.redrawAll(Waveform::Quality);
        return;
    }
    checking_ = true;
    auto check = std::make_shared<Check>();
    pending_ = check;
    std::thread([check, checker = checker_, purpose = purpose_, c]() mutable {
        std::string resolvedName;
        UserError r = runValidation(checker, purpose, c, &resolvedName);
        {
            std::lock_guard<std::mutex> lock(check->mutex);
            check->result = std::move(r);
            check->resolved = std::move(c);
            check->done = true;
        }
        wakeUi();  // onTick takes the verdict
    }).detach();
    nav.redrawAll(Waveform::Quality);
}

void SetupScreen::onTick(Nav& nav) {
    // 1. Check whether phone/computer Wi-Fi pairing just succeeded.
    if (auto paired = pair_.takeResult()) {
        checking_ = false;
        pending_.reset();
        error_.reset();
        finishConnected(paired->config, nav);
        return;
    }

    // 2. If Wi-Fi was off when Setup opened, start PairServer automatically once Wi-Fi connects.
    if (shown_ && purpose_.enablePairServer && !previewPair_ && !pair_.running() &&
        nav.nowMs() - lastIpRetryMs_ >= 2000) {
        lastIpRetryMs_ = nav.nowMs();
        startPairingIfNeeded();
        if (pair_.running() && mode_ == Mode::Pair) {
            nav.redrawAll(Waveform::Quality);
        }
    }

    // 3. Check whether manual Connect finished.
    if (!checking_ || !pending_) return;
    UserError verdict;
    Config resolved;
    {
        std::lock_guard<std::mutex> lock(pending_->mutex);
        if (!pending_->done) return;
        verdict = pending_->result;
        resolved = pending_->resolved;
    }
    checking_ = false;
    pending_.reset();
    if (verdict.kind != ErrorKind::None) {
        error_ = verdict;
        nav.redrawAll(Waveform::Quality);
        return;
    }
    finishConnected(resolved, nav);
}

void SetupScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    fillRect(cr, {0, 0, W(), H()}, 255);
    using Kind = SetupPurpose::Kind;
    drawHeader(cr,
               purpose_.kind == Kind::Add ? "Add an account"
               : purpose_.kind == Kind::Update ? "Update key"
                                               : "Set up Zotero",
               canGoBack_);
    if (!canGoBack_) {
        const Rect x = closeRect();
        closeIcon(cr, x.x + x.w / 2.0, x.y + x.h / 2.0, kSecondary);
    }

    const int contentW = W() - 2 * kMargin;

    if (mode_ == Mode::Pair) {
        std::string intro = "Scan with your phone, or open the address on your computer on the same Wi-Fi.";
        if (purpose_.kind == Kind::Add) {
            intro = "Sign in to another Zotero account from your phone or computer. Up to three accounts fit on this Kindle.";
        } else if (purpose_.kind == Kind::Update) {
            intro = "Update the API key or WebDAV details for " + purpose_.name + " from your phone or computer.";
        }
        drawText(cr, intro, {kSans, 8, 400, false, kSecondary}, {kMargin, kHeaderH + 14, contentW, 110}, 3);

        const Rect card = qrCardRect();
        fillRect(cr, card, 255);
        gray(cr, 185);
        cairo_set_line_width(cr, 3);
        roundedRect(cr, card.x + 1.5, card.y + 1.5, card.w - 3, card.h - 3, 22);
        cairo_stroke(cr);

        if (qr_ && !pairBaseUrl_.empty()) {
            const int footerH = 158;
            const Rect qrArea{card.x + 36, card.y + 28, card.w - 72, card.h - footerH - 36};
            drawQr(cr, *qr_, qrArea);

            hRule(cr, card.y + card.h - footerH, card.x + 32, card.x + card.w - 32);
            centredText(cr, pairBaseUrl_, {kSans, 8.5, 600, false, kInk},
                        {card.x + 24, card.y + card.h - footerH + 16, card.w - 48, 54});
            centredText(cr, "Computer code:  " + pairCode_, {kSans, 7.5, 500, false, kSecondary},
                        {card.x + 24, card.y + card.h - footerH + 74, card.w - 48, 52});
        } else {
            centredText(cr, "Wi-Fi is off", {kSerif, 12, 700, false, kInk},
                        {card.x + 40, card.y + card.h / 2 - 90, card.w - 80, 64});
            drawText(cr, "Turn on Wi-Fi from the top bar to pair with your phone or computer, or type your API key below.",
                     {kSans, 8, 400, false, kSecondary},
                     {card.x + 56, card.y + card.h / 2 - 10, card.w - 112, 140}, 3, Align::Center);
        }

        drawText(cr, "Use on home Wi-Fi or a personal hotspot. Credentials are encrypted before leaving your browser.",
                 {kSans, 6.5, 400, false, kTertiary},
                 {kMargin + 20, card.y + card.h + 20, contentW - 40, 84}, 2, Align::Center);

        const Rect sw = switchModeRect();
        drawButton(cr, sw, "Type API key on Kindle", false);
        centredText(cr, "Or drop config.json into the zotero folder over USB.",
                    {kSans, 6.5, 400, false, kTertiary},
                    {kMargin, sw.y + sw.h + 18, contentW, 44});
        return;
    }

    // Manual Mode: 1 API key field + collapsible WebDAV toggle.
    std::string intro = imported_
                            ? "Settings loaded from config.json. Connect to check them."
                            : "Create an API key at zotero.org/settings/keys with library and write access.";
    if (purpose_.kind == Kind::Add) {
        intro = "Another Zotero user's API key (zotero.org/settings/keys). Up to three accounts fit on this Kindle.";
    } else if (purpose_.kind == Kind::Update) {
        intro = "A new API key for " + purpose_.name + ", or new WebDAV details.";
    }
    drawText(cr, intro, {kSans, 8, 400, false, kSecondary}, {kMargin, kHeaderH + 10, contentW, 100}, 3);

    auto drawField = [&](int i) {
        const Rect f = fieldRect(i);
        drawText(cr, kLabels[i], {kSans, 7, 500, false, kSecondary}, {f.x, f.y - 38, f.w, 36}, 1);
        gray(cr, focus_ == i ? kInk : 170);
        cairo_set_line_width(cr, focus_ == i ? 4 : 3);
        roundedRect(cr, f.x + 2, f.y + 2, f.w - 4, f.h - 4, 14);
        cairo_stroke(cr);
        const Rect textBox{f.x + 28, f.y, f.w - 56, f.h};
        if (focus_ == i && i != 3 && !fields_[i].text().empty()) {
            drawEditableSingleLine(cr, fields_[i], {kSans, 8.5, 400}, textBox, true);
        } else {
            const std::string v = shownValue(i) + (focus_ == i ? "|" : "");
            centredText(cr, v, {kSans, 8.5, 400}, textBox, Align::Left);
        }
    };

    drawField(0);

    // Collapsible WebDAV toggle row
    const Rect tog = webdavToggleRect();
    const int boxSz = 36;
    const Rect box{tog.x + 4, tog.y + (tog.h - boxSz) / 2, boxSz, boxSz};
    if (webdavOpen_) {
        gray(cr, kInk);
        roundedRect(cr, box.x, box.y, box.w, box.h, 8);
        cairo_fill(cr);
        gray(cr, 255);
        cairo_set_line_width(cr, 4.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_move_to(cr, box.x + 8, box.y + 18);
        cairo_line_to(cr, box.x + 15, box.y + 26);
        cairo_line_to(cr, box.x + 28, box.y + 10);
        cairo_stroke(cr);
    } else {
        gray(cr, 140);
        cairo_set_line_width(cr, 3);
        roundedRect(cr, box.x + 1.5, box.y + 1.5, box.w - 3, box.h - 3, 8);
        cairo_stroke(cr);
    }
    centredText(cr, "Using WebDAV for PDFs", {kSans, 8, 500, false, kInk},
                {box.x + box.w + 20, tog.y, tog.w - 220, tog.h}, Align::Left);
    centredText(cr, webdavOpen_ ? "Hide" : "Optional", {kSans, 7, 400, false, kTertiary},
                {tog.x + tog.w - 160, tog.y, 156, tog.h}, Align::Right);

    if (webdavOpen_) {
        for (int i = 1; i < kFields; ++i) drawField(i);
    }

    const Rect conn = connectRect();
    drawButton(cr, conn, checking_ ? "Checking…" : "Connect", true);

    int belowY = conn.y + conn.h + 20;
    if (purpose_.enablePairServer || previewPair_) {
        const Rect sw = switchModeRect();
        drawButton(cr, sw, "Pair with phone or computer", false);
        belowY = sw.y + sw.h + 20;
    }

    if (error_) {
        const int bannerH = std::min(150, std::max(100, H() - belowY - 20));
        drawBanner(cr, {0, belowY, W(), bannerH}, *error_);
    }
}

bool SetupScreen::dragsAtOnceFrom(Point at) const {
    if (mode_ != Mode::Manual || checking_ || focus_ < 0 || focus_ == 3) return false;
    return fieldRect(focus_).contains(at);
}

void SetupScreen::onGesture(const Gesture& g, Nav& nav) {
    if (mode_ == Mode::Manual && !checking_ && focus_ >= 0 && focus_ != 3 &&
        (g.type == GestureType::DragStart || g.type == GestureType::DragMove || g.type == GestureType::DragEnd)) {
        const Rect f = fieldRect(focus_);
        const Rect textBox{f.x + 28, f.y, f.w - 56, f.h};
        if (handleSingleLineEditGesture(fields_[focus_], g, {kSans, 8.5, 400}, textBox, f, f, nav)) return;
    }
    if (g.type != GestureType::Tap) return;
    if (canGoBack_ && headerBackRect().contains(g.pos)) {
        nav.keyboard().hide();
        stopPairing();
        nav.pop();
        return;
    }
    if (!canGoBack_ && closeRect().contains(g.pos)) {
        nav.keyboard().hide();
        stopPairing();
        nav.quit();  // the launcher returns to the Kindle home
        return;
    }
    if (checking_) return;

    if (mode_ == Mode::Pair) {
        if (switchModeRect().contains(g.pos)) {
            mode_ = Mode::Manual;
            nav.redrawAll(Waveform::Quality);
        }
        return;
    }

    if (connectRect().contains(g.pos)) {
        connect(nav);
        return;
    }
    if ((purpose_.enablePairServer || previewPair_) && switchModeRect().contains(g.pos)) {
        nav.keyboard().hide();
        focus_ = -1;
        mode_ = Mode::Pair;
        startPairingIfNeeded();
        nav.redrawAll(Waveform::Quality);
        return;
    }
    if (webdavToggleRect().contains(g.pos)) {
        webdavOpen_ = !webdavOpen_;
        if (!webdavOpen_ && focus_ >= 1) {
            focus_ = -1;
            nav.keyboard().hide();
        }
        nav.redrawAll(Waveform::Quality);
        return;
    }
    const int visibleFields = webdavOpen_ ? kFields : 1;
    for (int i = 0; i < visibleFields; ++i) {
        if (fieldRect(i).contains(g.pos)) {
            const bool alreadyFocused = (focus_ == i);
            focus_ = i;
            nav.keyboard().show();
            if (alreadyFocused && i != 3 && !fields_[i].text().empty()) {
                const Rect f = fieldRect(i);
                const Rect textBox{f.x + 28, f.y, f.w - 56, f.h};
                handleSingleLineEditGesture(fields_[i], g, {kSans, 8.5, 400}, textBox, f, f, nav);
            } else {
                nav.redrawAll(Waveform::Quality);
            }
            return;
        }
    }
    if (focus_ >= 0) {
        focus_ = -1;
        nav.keyboard().hide();
        nav.redrawAll(Waveform::Quality);
    }
}

void SetupScreen::onKey(const KeyEvent& k, Nav& nav) {
    if (mode_ != Mode::Manual || focus_ < 0) return;
    const int visibleFields = webdavOpen_ ? kFields : 1;
    if (k.code == KeyEvent::Code::Return || k.code == KeyEvent::Code::Escape) {
        focus_ = k.code == KeyEvent::Code::Return && focus_ + 1 < visibleFields ? focus_ + 1 : -1;
        if (focus_ < 0) nav.keyboard().hide();
        nav.redrawAll(Waveform::Quality);
        return;
    }
    fields_[focus_].apply(k);
    nav.damage(fieldRect(focus_), Waveform::Fast);
}

}  // namespace zk
