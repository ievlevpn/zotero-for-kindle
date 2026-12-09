#include "screens/settings.h"

#include <algorithm>
#include <filesystem>

#include "app/catalog_service.h"
#include "app/settings_store.h"
#include "net/errors.h"
#include "screens/group_libraries.h"
#include "screens/plugin_entries.h"
#include "screens/read_tag.h"
#include "screens/settings_home.h"
#include "ui/metrics.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/widgets.h"

namespace zk {

using namespace theme;

namespace {

int W() { return metrics().width; }
int H() { return metrics().height; }

constexpr int kTabStripH = 84;
constexpr const char* kTabLabels[3] = {"Sync", "Display", "App"};
constexpr int kIntervals[4] = {0, 5, 10, 30};
constexpr const char* kIntervalLabels[4] = {"Off", "5 min", "10 min", "30 min"};
constexpr const char* kScribbleSyncLabels[3] = {"On close", "While writing", "Manual"};
constexpr const char* kUiScaleLabels[4] = {"Auto", "Standard", "Large", "Larger"};
constexpr const char* kPdfContrastLabels[4] = {"Off", "Light", "Medium", "Dark"};
constexpr const char* kScribblePageLabels[4] = {"A4", "Letter", "A5", "Wide"};

struct SyncRows {
    int account, webDav, readTag, interval, scribbles, highlights, storage, rule;
};
constexpr SyncRows kSyncRows{252, 392, 532, 672, 848, 1072, 1292, 24};
constexpr SyncRows kSyncCompact{244, 360, 472, 588, 750, 954, 1140, 18};
const SyncRows& syncRows() { return H() < 1450 ? kSyncCompact : kSyncRows; }

struct DisplayRows {
    int uiScale, pdfContrast, flash, fullscreen, hideFooter, rule;
};
constexpr DisplayRows kDisplayRows{256, 520, 784, 944, 1134, 30};
constexpr DisplayRows kDisplayCompact{248, 504, 760, 910, 1086, 26};
const DisplayRows& displayRows() { return H() < 1450 ? kDisplayCompact : kDisplayRows; }

struct AppRows {
    int plugins, home, scribble, about, rowH, rule;
};
constexpr AppRows kAppRows{256, 386, 516, 756, 120, 24};
constexpr AppRows kAppNoHome{256, 0, 386, 626, 120, 24};
const AppRows& appRows(bool home) { return home ? kAppRows : kAppNoHome; }

Rect fourButtonRect(int i, int y) {
    const int w = std::min(259, (W() - 2 * kMargin - 3 * 20) / 4);
    return {kMargin + i * (w + 20), y, w, 80};
}

Rect threeButtonRect(int i, int y) {
    const int w = std::min(352, (W() - 2 * kMargin - 2 * 20) / 3);
    return {kMargin + i * (w + 20), y, w, 80};
}

std::string mb(int64_t bytes) {
    if (bytes < 1024 * 1024) return std::to_string((bytes + 1023) / 1024) + " KB";
    return std::to_string((bytes + 512 * 1024) / (1024 * 1024)) + " MB";
}

}  // namespace

SettingsScreen::SettingsScreen(Config c, std::function<void(Nav&)> changeAccount, Updater* updater,
                               std::function<void(Nav&)> openUpdate,
                               std::function<std::optional<std::string>()> pendingUpdate, PluginHostFn plugins, PluginsOff pluginsOff)
    : config_(std::move(c)), changeAccount_(std::move(changeAccount)), updater_(updater),
      openUpdate_(std::move(openUpdate)), pendingUpdate_(std::move(pendingUpdate)), plugins_(std::move(plugins)),
      pluginsOff_(std::move(pluginsOff)) {}

Rect SettingsScreen::tabRect(int i) const {
    const int totalW = W() - 2 * kMargin;
    const int w = totalW / 3;
    const int x = kMargin + i * w;
    return {x, kHeaderH, i == 2 ? (kMargin + totalW - x) : w, kTabStripH};
}

// ---- Sync tab rects ----
Rect SettingsScreen::accountRect() const { return {W() - kMargin - 240, syncRows().account + (H() < 1450 ? 10 : 18), 240, 80}; }
Rect SettingsScreen::groupsRect() const {
    const SyncRows& r = syncRows();
    return {kMargin, r.webDav - r.rule, W() - 2 * kMargin, r.readTag - r.webDav};
}
Rect SettingsScreen::readTagRect() const { return {W() - kMargin - 240, syncRows().readTag + (H() < 1450 ? 10 : 18), 240, 80}; }
Rect SettingsScreen::intervalRect(int i) const { return fourButtonRect(i, syncRows().interval + (H() < 1450 ? 52 : 56)); }
Rect SettingsScreen::scribbleSyncRect(int i) const {
    return threeButtonRect(i, syncRows().scribbles + (H() < 1450 ? 94 : 102));
}
Rect SettingsScreen::toggleRect() const { return {W() - kMargin - 140, syncRows().highlights, 140, 80}; }
Rect SettingsScreen::storageTextRect() const {
    const int w = W() - 2 * kMargin - 460;
    return confirmRemove_ && keptCount_ > 0 ? Rect{kMargin, syncRows().storage + 2, w, 100}
                                            : Rect{kMargin, syncRows().storage + 24, w, 50};
}
Rect SettingsScreen::removeRect() const { return {W() - kMargin - 420, syncRows().storage + (H() < 1450 ? 8 : 10), 420, 80}; }

// ---- Display tab rects ----
Rect SettingsScreen::uiScaleRect(int i) const { return fourButtonRect(i, displayRows().uiScale + 124); }
Rect SettingsScreen::pdfContrastRect(int i) const { return fourButtonRect(i, displayRows().pdfContrast + 124); }
Rect SettingsScreen::flashMinusRect() const { return {W() - kMargin - 460, displayRows().flash + 10, 120, 80}; }
Rect SettingsScreen::flashPlusRect() const { return {W() - kMargin - 120, displayRows().flash + 10, 120, 80}; }
Rect SettingsScreen::fullscreenToggleRect() const { return {W() - kMargin - 140, displayRows().fullscreen + 10, 140, 80}; }
Rect SettingsScreen::hideFooterToggleRect() const { return {W() - kMargin - 140, displayRows().hideFooter + 10, 140, 80}; }

// ---- App tab rects ----
Rect SettingsScreen::pluginsRect() const {
    const AppRows& r = appRows(homeRow_);
    return {kMargin, r.plugins - r.rule, W() - 2 * kMargin, r.rowH};
}
Rect SettingsScreen::homeRect() const {
    if (!homeRow_) return {};
    const AppRows& r = appRows(homeRow_);
    return {kMargin, r.home - r.rule, W() - 2 * kMargin, r.rowH};
}
Rect SettingsScreen::scribblePageSizeRect(int i) const { return fourButtonRect(i, appRows(homeRow_).scribble + 114); }
Rect SettingsScreen::aboutTextRect() const { return {kMargin, appRows(homeRow_).about + 54, W() - 2 * kMargin - 460, 96}; }
Rect SettingsScreen::updateRect() const { return {W() - kMargin - 420, appRows(homeRow_).about + 20, 420, 80}; }

std::string SettingsScreen::pluginsLine() const {
    if (!pluginsOff_.reason.empty())
        return pluginsOff_.reason.find("stopped") != std::string::npos ? "Off (safe mode)" : "Off";
    return pluginsSummary(plugins_ ? plugins_() : nullptr);
}

bool SettingsScreen::hasReadyUpdate() const {
    if (!updater_ || !openUpdate_) return false;
    using Phase = Updater::Status::Phase;
    const Phase p = updater_->status().phase;
    return p == Phase::Available || p == Phase::NotInstallable || p == Phase::Downloaded;
}

std::string SettingsScreen::accountLine() const {
    const std::string user = "User ID " + std::to_string(config_.userId);
    if (!groupsRow_) return user;  // WebDAV has its own row
    return user + " · " + (config_.webdavUrl.empty() ? "files from Zotero storage" : "WebDAV: " + hostOf(config_.webdavUrl));
}

std::string SettingsScreen::updateLine() const {
    if (!updateResult_.empty()) return updateResult_;
    if (pendingUpdate_)
        if (const auto v = pendingUpdate_()) return "Update available: " + *v;
    return "Version " + (updater_ ? updater_->current() : appVersion()).str() + " · open source (AGPL-3.0)";
}

std::string SettingsScreen::storageLine() const {
    if (confirmRemove_ && keptCount_ > 0)
        return "Removes " + mb(downloadedBytes_) + " and stops keeping " + std::to_string(keptCount_) +
               (keptCount_ == 1 ? " collection" : " collections") + " downloaded";
    return "Downloaded files: " + mb(downloadedBytes_);
}

TextStyle SettingsScreen::storageStyle(bool confirming) {
    return confirming ? TextStyle{kSans, 7.5, 500} : TextStyle{kSans, 8.5, 500};
}

int SettingsScreen::keptCountFor(Library& lib) {
    int n = 0;
    for (const auto& key : lib.keptCollections()) n += lib.libraryShown(lib.libraryOf(key).value_or(kMyLibrary));
    return n;
}

void SettingsScreen::load(Nav& nav) {
    Library& lib = nav.library();
    const AppSettings s = loadSettings(lib, nav.device());
    interval_ = s.syncIntervalMinutes;
    scribbleSyncMode_ = s.scribbleSyncMode;
    flashEvery_ = s.flashEvery;
    uiScale_ = s.uiScale;
    pdfContrast_ = s.pdfContrast;
    fullscreen_ = s.fullscreenReading;
    hideFooter_ = s.hideFooter;
    scribblePageSize_ = s.scribblePageSize;
    autoUiScale_ = nav.autoUiScale();
    allOffline_ = lib.allAnnotationsOffline();
    readTag_ = lib.readTag();
    keptCount_ = keptCountFor(lib);
    const auto libs = lib.libraries(true);
    const GroupAccess access = lib.keyGroupAccess();
    groupsRow_ = libs.size() > 1 || access == GroupAccess::None;  // None is only ever read when groups are listed
    groupsLine_ = groupLibrariesSummary(libs, access);
    downloadedBytes_ = 0;
    for (const auto& a : lib.downloadedAttachments()) {
        std::error_code ec;
        const auto n = std::filesystem::file_size(a.localPath, ec);
        if (!ec) downloadedBytes_ += static_cast<int64_t>(n);
    }
}

void SettingsScreen::loadHome(Nav& nav) {
    PluginEntries* e = nav.pluginEntries();
    homeVersion_ = e ? std::optional<uint64_t>(e->version()) : std::nullopt;
    const HomeChoices c = homeChoices(nav, plugins_ ? plugins_() : nullptr);
    homeRow_ = e && (c.options.size() > 1 || !c.stored.empty());
    homeLine_ = c.line();
}

void SettingsScreen::onShow(Nav& nav) {
    if (configFn_) config_ = configFn_();
    load(nav);
    loadHome(nav);
    pluginsDot_ = nav.catalog() && nav.catalog()->updatesWaiting() > 0;
    confirmRemove_ = false;
    // A check already running (the Home banner's): its answer opens the update screen as ours would.
    if (updater_ && updater_->status().phase == Updater::Status::Phase::Checking) checking_ = true;
}

void SettingsScreen::draw(Canvas& canvas) {
    cairo_t* cr = canvas.cr();
    fillRect(cr, {0, 0, W(), H()}, 255);
    drawHeader(cr, "Settings", true);

    // Top tab strip: Sync | Display | App
    const int stripBottom = kHeaderH + kTabStripH;
    hRule(cr, stripBottom, 0, W());
    const bool appAttention = pluginsDot_ || hasReadyUpdate() || (pendingUpdate_ && pendingUpdate_().has_value());
    for (int i = 0; i < 3; ++i) {
        const Rect tr = tabRect(i);
        const bool active = static_cast<int>(tab_) == i;
        const TextStyle ts{kSans, 8.5, active ? 700 : 400, false, active ? kInk : kSecondary};
        centredText(cr, kTabLabels[i], ts, tr);
        if (i == 2 && appAttention && !active) {
            const int tw = measureText(kTabLabels[i], ts, tr.w, 1).width;
            gray(cr, kInk);
            cairo_arc(cr, tr.x + (tr.w + tw) / 2.0 + 18, tr.y + tr.h / 2.0 - 12, 7, 0, 2 * 3.14159265);
            cairo_fill(cr);
        }
        if (active) fillRect(cr, {tr.x + 24, stripBottom - 4, tr.w - 48, 4}, kInk);
    }

    const TextStyle label{kSans, 8.5, 500}, value{kSans, 7.5, 400, false, kSecondary};
    const int w = W() - 2 * kMargin;

    if (tab_ == Tab::Sync) {
        const SyncRows& r = syncRows();
        const int subOff = H() < 1450 ? 46 : 52;
        drawText(cr, "Accounts", label, {kMargin, r.account, w, 50}, 1);
        drawText(cr, accountLine(), value, {kMargin, r.account + subOff, w - 260, 50}, 1);
        drawButton(cr, accountRect(), "Manage…", false);
        hRule(cr, r.webDav - r.rule, kMargin, W() - kMargin);

        if (groupsRow_) {  // in WebDAV's place (the account row names it): the whole row opens the list
            drawText(cr, "Group libraries", label, {kMargin, r.webDav, w - 50, 50}, 1);
            drawText(cr, groupsLine_, value, {kMargin, r.webDav + subOff, w - 50, 50}, 1);
            const Rect band = groupsRect();
            centredText(cr, "›", {kSans, 12, 400, false, kSecondary}, {band.x + band.w - 30, band.y, 30, band.h}, Align::Right);
        } else {
            drawText(cr, "WebDAV", label, {kMargin, r.webDav, w, 50}, 1);
            drawText(cr, config_.webdavUrl.empty() ? "Not used: files come from Zotero storage" : hostOf(config_.webdavUrl), value,
                     {kMargin, r.webDav + subOff, w, 50}, 1);
        }
        hRule(cr, r.readTag - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Read tag", label, {kMargin, r.readTag, w - 260, 50}, 1);
        drawText(cr, "Items tagged “" + readTag_ + "” in Zotero show as read", value, {kMargin, r.readTag + subOff, w - 260, 50}, 1);
        drawButton(cr, readTagRect(), "Change…", false);
        hRule(cr, r.interval - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Sync every", label, {kMargin, r.interval, w, 50}, 1);
        int active = 2;
        for (int i = 0; i < 4; ++i)
            if (kIntervals[i] == interval_) active = i;
        for (int i = 0; i < 4; ++i) drawButton(cr, intervalRect(i), kIntervalLabels[i], i == active);
        hRule(cr, r.scribbles - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Scribbles.pdf sync", label, {kMargin, r.scribbles, w, 50}, 1);
        const char* scrDesc =
            scribbleSyncMode_ == 1 ? "Uploads shortly after pauses while writing."
            : scribbleSyncMode_ == 2
                ? "Saves locally only; uploads only when you tap Sync."
                : "Saves locally; uploads when you close the scratchpad or book.";
        drawText(cr, scrDesc, value, {kMargin, r.scribbles + (H() < 1450 ? 46 : 48), w, 50}, 1);
        for (int i = 0; i < 3; ++i) drawButton(cr, scribbleSyncRect(i), kScribbleSyncLabels[i], i == scribbleSyncMode_);
        hRule(cr, r.highlights - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Keep all highlights offline", label, {kMargin, r.highlights + 2, w - 180, 50}, 1);
        drawText(cr,
                 allOffline_ ? "Every highlight is downloaded and searchable offline."
                             : "Off: a book's highlights download when you open it. On: all of them (the first "
                               "time can take 15 minutes).",
                 value, {kMargin, r.highlights + (H() < 1450 ? 50 : 56), w - 180, 120}, 3);
        drawToggle(cr, toggleRect(), allOffline_);
        hRule(cr, r.storage - r.rule, kMargin, W() - kMargin);

        const bool confirmingKept = confirmRemove_ && keptCount_ > 0;
        drawText(cr, storageLine(), storageStyle(confirmingKept), storageTextRect(), confirmingKept ? 2 : 1);
        drawButton(cr, removeRect(), confirmRemove_ ? "Tap again to remove" : "Remove all", false);
        return;
    }

    if (tab_ == Tab::Display) {
        const DisplayRows& r = displayRows();
        drawText(cr, "Text & UI size", label, {kMargin, r.uiScale, w, 50}, 1);
        std::string scaleDesc = "Scales menus and lists crisply. Books keep their own size.";
        if (uiScale_ == 0)
            scaleDesc = std::string("Follows Kindle Display Size (") +
                        (autoUiScale_ > 1.05 ? "Large · 1.2×" : "Standard · 1.0×") + "). Books keep their size.";
        drawText(cr, scaleDesc, value, {kMargin, r.uiScale + 54, w, 80}, 2);
        for (int i = 0; i < 4; ++i) drawButton(cr, uiScaleRect(i), kUiScaleLabels[i], i == uiScale_);
        hRule(cr, r.pdfContrast - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Page contrast", label, {kMargin, r.pdfContrast, w, 50}, 1);
        drawText(cr, "Darkens thin text, web articles, and scans for e-ink (Medium recommended).", value,
                 {kMargin, r.pdfContrast + 54, w, 80}, 2);
        for (int i = 0; i < 4; ++i) drawButton(cr, pdfContrastRect(i), kPdfContrastLabels[i], i == pdfContrast_);
        hRule(cr, r.flash - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Full refresh every", label, {kMargin, r.flash + 24, w - 480, 50}, 1);
        drawButton(cr, flashMinusRect(), "−", false);
        drawButton(cr, flashPlusRect(), "+", false);
        centredText(cr, std::to_string(flashEvery_) + (flashEvery_ == 1 ? " page" : " pages"), {kSans, 8, 400},
                    {flashMinusRect().x + 120, r.flash + 10, flashPlusRect().x - flashMinusRect().x - 120, 80});
        hRule(cr, r.fullscreen - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Fullscreen reading", label, {kMargin, r.fullscreen + 4, w - 180, 50}, 1);
        drawText(cr, "Hides the Kindle status bar while reading. Shown again when menus open.", value,
                 {kMargin, r.fullscreen + 58, w - 180, 90}, 2);
        drawToggle(cr, fullscreenToggleRect(), fullscreen_);
        hRule(cr, r.hideFooter - r.rule, kMargin, W() - kMargin);

        drawText(cr, "Hide bottom bar", label, {kMargin, r.hideFooter + 4, w - 180, 50}, 1);
        drawText(cr, "Hides the reading footer for a full-height page. Controls stay in the menu.", value,
                 {kMargin, r.hideFooter + 58, w - 180, 90}, 2);
        drawToggle(cr, hideFooterToggleRect(), hideFooter_);
        return;
    }

    // Tab::App
    const AppRows& r = appRows(homeRow_);
    const Rect band = pluginsRect();
    const bool canOpen = plugins_ && plugins_();
    centredText(cr, "Plugins", label, {band.x, band.y, 300, band.h}, Align::Left);
    if (pluginsDot_) {  // plugin updates are waiting (as on Home's puzzle icon)
        const int labelW = measureText("Plugins", label, 300, 1).width;
        gray(cr, kInk);
        cairo_arc(cr, band.x + labelW + 26, band.y + band.h / 2.0 - 14, 10, 0, 2 * 3.14159265);
        cairo_fill(cr);
    }
    centredText(cr, pluginsLine(), value, {band.x + 300, band.y, band.w - 300 - (canOpen ? 50 : 0), band.h}, Align::Right);
    if (canOpen) centredText(cr, "›", {kSans, 12, 400, false, kSecondary}, {band.x + band.w - 30, band.y, 30, band.h}, Align::Right);

    if (homeRow_) {  // the whole row opens the choice
        hRule(cr, r.home - r.rule, kMargin, W() - kMargin);
        const Rect home = homeRect();
        centredText(cr, "Home", label, {home.x, home.y, 300, home.h}, Align::Left);
        centredText(cr, homeLine_, value, {home.x + 300, home.y, home.w - 350, home.h}, Align::Right);
        centredText(cr, "›", {kSans, 12, 400, false, kSecondary}, {home.x + home.w - 30, home.y, 30, home.h}, Align::Right);
    }
    hRule(cr, r.scribble - r.rule, kMargin, W() - kMargin);
    drawText(cr, "Scratchpad page", label, {kMargin, r.scribble, w, 50}, 1);
    drawText(cr, "Fixed page size for new Scribbles.pdf pages. Swipe up/down to scroll.", value,
             {kMargin, r.scribble + 52, w, 56}, 1);
    for (int i = 0; i < 4; ++i) drawButton(cr, scribblePageSizeRect(i), kScribblePageLabels[i], i == scribblePageSize_);
    hRule(cr, r.about - r.rule, kMargin, W() - kMargin);

    drawText(cr, "Zotero for Kindle", label, {kMargin, r.about, w - 460, 50}, 1);
    drawText(cr, updateLine(), value, aboutTextRect(), 2);
    drawButton(cr, updateRect(), checking_ ? "Checking…" : hasReadyUpdate() ? "View update" : "Check for updates", false);
}

void SettingsScreen::onTick(Nav& nav) {
    if (PluginEntries* e = nav.pluginEntries(); e && homeVersion_ != e->version()) {  // plugins loaded or went
        const bool row = homeRow_;
        const std::string line = homeLine_;
        loadHome(nav);
        if (tab_ == Tab::App) {
            if (row != homeRow_) nav.redrawAll(Waveform::Quality);  // the rows move
            else if (line != homeLine_) nav.damage(homeRect(), Waveform::Ui);
        }
    }
    if (const bool dot = nav.catalog() && nav.catalog()->updatesWaiting() > 0; dot != pluginsDot_) {
        pluginsDot_ = dot;
        nav.damage(tab_ == Tab::App ? pluginsRect() : tabRect(2), Waveform::Ui);
    }
    if (!checking_ || !updater_) return;
    using Phase = Updater::Status::Phase;
    const Updater::Status st = updater_->status();
    if (st.phase == Phase::Checking) return;
    checking_ = false;
    if (st.phase == Phase::UpToDate) {
        updateResult_ = "You have the latest version.";
    } else if (st.phase == Phase::Failed && !st.mustRestart) {
        updateResult_ = st.error.message;
    } else if (st.phase != Phase::Idle) {  // a newer release, or an update already under way
        if (openUpdate_) openUpdate_(nav);
    }
    if (tab_ == Tab::App) nav.damage({0, appRows(homeRow_).about - 10, W(), 200}, Waveform::Ui);
    else nav.damage(tabRect(2), Waveform::Ui);
}

void SettingsScreen::onGesture(const Gesture& g, Nav& nav) {
    if (g.type == GestureType::Swipe) {
        const int cur = static_cast<int>(tab_);
        const int next = g.dir == Direction::Left ? cur + 1 : g.dir == Direction::Right ? cur - 1 : cur;
        if (next != cur && next >= 0 && next < 3) {
            tab_ = static_cast<Tab>(next);
            confirmRemove_ = false;
            nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
        }
        return;
    }
    if (g.type != GestureType::Tap) return;
    if (headerBackRect().contains(g.pos)) {
        nav.pop();
        return;
    }
    for (int i = 0; i < 3; ++i) {
        if (tabRect(i).contains(g.pos)) {
            const Tab want = static_cast<Tab>(i);
            if (want != tab_) {
                tab_ = want;
                confirmRemove_ = false;
                nav.damage({0, kHeaderH, W(), H() - kHeaderH}, Waveform::Quality);
            }
            return;
        }
    }

    if (tab_ == Tab::Sync) {
        if (accountRect().contains(g.pos)) {
            if (changeAccount_) changeAccount_(nav);
            return;
        }
        if (readTagRect().contains(g.pos)) {
            nav.push(std::make_unique<ReadTagScreen>());
            return;
        }
        if (groupsRow_ && groupsRect().contains(g.pos)) {
            nav.push(std::make_unique<GroupLibrariesScreen>());
            return;
        }
        for (int i = 0; i < 4; ++i)
            if (intervalRect(i).contains(g.pos)) {
                AppSettings s = loadSettings(nav.library(), nav.device());
                s.syncIntervalMinutes = kIntervals[i];
                saveSettings(nav.library(), nav.device(), s);
                interval_ = kIntervals[i];
                nav.sync().setIntervalMinutes(interval_);
                nav.damage({0, syncRows().interval, W(), 160}, Waveform::Ui);
                return;
            }
        for (int i = 0; i < 3; ++i)
            if (scribbleSyncRect(i).contains(g.pos)) {
                if (i != scribbleSyncMode_) {
                    AppSettings s = loadSettings(nav.library(), nav.device());
                    s.scribbleSyncMode = scribbleSyncMode_ = i;
                    saveSettings(nav.library(), nav.device(), s);
                    nav.sync().setScribbleSyncMode(scribbleSyncMode_);
                    nav.damage({0, syncRows().scribbles, W(), 200}, Waveform::Ui);
                }
                return;
            }
        if (toggleRect().contains(g.pos)) {
            allOffline_ = !allOffline_;
            nav.sync().setAllHighlightsOffline(allOffline_);
            nav.damage({0, syncRows().highlights, W(), 200}, Waveform::Ui);
            return;
        }
        if (removeRect().contains(g.pos)) {
            if (!confirmRemove_) {
                confirmRemove_ = true;
            } else {
                confirmRemove_ = false;
                // Kept collections would download it all again: they stop being kept (as the line said).
                for (const auto& key : nav.library().keptCollections()) nav.library().setCollectionKept(key, false);
                keptCount_ = 0;
                nav.sync().removeDownloads();
            }
            nav.damage({0, syncRows().storage, W(), 200}, Waveform::Ui);
            return;
        }
        if (confirmRemove_) {
            confirmRemove_ = false;
            nav.damage({0, syncRows().storage, W(), 200}, Waveform::Ui);
        }
        return;
    }

    if (tab_ == Tab::Display) {
        for (int i = 0; i < 4; ++i) {
            if (uiScaleRect(i).contains(g.pos)) {
                if (i == uiScale_) return;
                AppSettings s = loadSettings(nav.library(), nav.device());
                s.uiScale = i;
                saveSettings(nav.library(), nav.device(), s);
                uiScale_ = i;
                nav.setUiScale(uiScaleFactor(uiScale_, autoUiScale_));
                nav.damage({0, displayRows().uiScale, W(), 220}, Waveform::Ui);
                return;
            }
        }
        for (int i = 0; i < 4; ++i) {
            if (pdfContrastRect(i).contains(g.pos)) {
                if (i == pdfContrast_) return;
                AppSettings s = loadSettings(nav.library(), nav.device());
                s.pdfContrast = i;
                saveSettings(nav.library(), nav.device(), s);
                pdfContrast_ = i;
                nav.damage({0, displayRows().pdfContrast, W(), 220}, Waveform::Ui);
                return;
            }
        }
        if (flashMinusRect().contains(g.pos) || flashPlusRect().contains(g.pos)) {
            AppSettings st = loadSettings(nav.library(), nav.device());
            st.flashEvery = std::clamp(st.flashEvery + (flashPlusRect().contains(g.pos) ? 1 : -1), 1, 12);
            saveSettings(nav.library(), nav.device(), st);
            flashEvery_ = st.flashEvery;
            nav.damage({0, displayRows().flash, W(), 120}, Waveform::Ui);
            return;
        }
        const Rect fsRow{kMargin, displayRows().fullscreen - displayRows().rule, W() - 2 * kMargin, 160};
        if (fullscreenToggleRect().contains(g.pos) || fsRow.contains(g.pos)) {
            AppSettings st = loadSettings(nav.library(), nav.device());
            st.fullscreenReading = !fullscreen_;
            saveSettings(nav.library(), nav.device(), st);
            fullscreen_ = st.fullscreenReading;
            nav.damage({0, displayRows().fullscreen, W(), 160}, Waveform::Ui);
            return;
        }
        const Rect hfRow{kMargin, displayRows().hideFooter - displayRows().rule, W() - 2 * kMargin, 160};
        if (hideFooterToggleRect().contains(g.pos) || hfRow.contains(g.pos)) {
            AppSettings st = loadSettings(nav.library(), nav.device());
            st.hideFooter = !hideFooter_;
            saveSettings(nav.library(), nav.device(), st);
            hideFooter_ = st.hideFooter;
            nav.damage({0, displayRows().hideFooter, W(), 160}, Waveform::Ui);
            return;
        }
        return;
    }

    // Tab::App
    for (int i = 0; i < 4; ++i) {
        if (scribblePageSizeRect(i).contains(g.pos)) {
            if (i != scribblePageSize_) {
                AppSettings st = loadSettings(nav.library(), nav.device());
                st.scribblePageSize = scribblePageSize_ = i;
                saveSettings(nav.library(), nav.device(), st);
                nav.damage({0, appRows(homeRow_).scribble, W(), 210}, Waveform::Ui);
            }
            return;
        }
    }
    if (updateRect().contains(g.pos)) {
        if (!updater_ || checking_) return;
        if (hasReadyUpdate()) {
            openUpdate_(nav);
            return;
        }
        updateResult_.clear();
        updater_->reset();
        updater_->check();
        checking_ = true;
        nav.damage({0, appRows(homeRow_).about - 10, W(), 200}, Waveform::Ui);
        return;
    }
    if (homeRow_ && homeRect().contains(g.pos)) {
        nav.push(std::make_unique<HomeSettingScreen>(plugins_));
        return;
    }
    if (pluginsRect().contains(g.pos)) {
        if (plugins_ && plugins_()) nav.push(std::make_unique<PluginsScreen>(plugins_, pluginsOff_));
        return;
    }
}

void SettingsScreen::onSyncEvent(const SyncEvent& e, Nav& nav) {
    if (e.kind != SyncEvent::Kind::SyncFinished && e.kind != SyncEvent::Kind::DownloadFinished) return;
    const bool groups = groupsRow_;
    const std::string line = groupsLine_;
    load(nav);
    if (tab_ != Tab::Sync) return;
    nav.damage({0, syncRows().storage, W(), 200}, Waveform::Quality);
    if (groups != groupsRow_)
        nav.damage({0, syncRows().account, W(), syncRows().readTag - syncRows().account}, Waveform::Quality);
    else if (line != groupsLine_)
        nav.damage(groupsRect(), Waveform::Ui);
}

}  // namespace zk
