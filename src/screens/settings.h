#pragma once
// Settings (spec §7.7): Accounts (Manage… opens Settings → Accounts), WebDAV, the read tag, sync interval, "Keep all highlights
// offline", downloaded files, full refresh, plugins, Home (only when some running plugin has a
// home screen, or one was chosen: settings_home.h), about. With group libraries (or a key that
// can't read them), the account row also names where files come from, and WebDAV's place is the
// Group libraries row: a summary and "›", opening the list of groups with a switch each.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "screens/plugins.h"
#include "screens/screen.h"
#include "ui/text.h"
#include "sync/config.h"
#include "update/updater.h"

namespace zk {

class SettingsScreen final : public Screen {
public:
    // Collections kept downloaded that still download: a hidden group's (switched off, gone,
    // unreadable) aren't counted.
    static int keptCountFor(Library&);
    // `updater` (may be null): the About row's Check for updates; `openUpdate` pushes the update
    // screen when the check finds a newer release. `pendingUpdate`: a newer version the weekly
    // check found (UpdateNotice), for the About row. `plugins` (may be null, or give null): the
    // current plugin host, for the Plugins row.
    // `changeAccount`: Manage… on the Accounts row (Settings → Accounts).
    SettingsScreen(Config, std::function<void(Nav&)> changeAccount, Updater* updater = nullptr,
                   std::function<void(Nav&)> openUpdate = nullptr,
                   std::function<std::optional<std::string>()> pendingUpdate = nullptr, PluginHostFn plugins = nullptr,
                   PluginsOff pluginsOff = {});
    void setConfigProvider(std::function<Config()> fn) { configFn_ = std::move(fn); }
    void draw(Canvas&) override;
    void onGesture(const Gesture&, Nav&) override;
    void onSyncEvent(const SyncEvent&, Nav&) override;
    void onShow(Nav&) override;
    void onTick(Nav&) override;
    bool showsTabBar() const override { return false; }

    Rect intervalRect(int i) const;  // Off, 5, 10, 30 min
    Rect toggleRect() const;
    Rect removeRect() const;
    Rect accountRect() const;
    Rect readTagRect() const;  // Change… opens ReadTagScreen
    Rect flashMinusRect() const;  // "Full refresh every N pages" (reader), 1–12
    Rect flashPlusRect() const;
    Rect updateRect() const;
    Rect pluginsRect() const;  // the whole Plugins row: opens the list
    bool homeRow() const { return homeRow_; }
    Rect homeRect() const;  // the whole Home row (empty without it): opens Settings → Home
    std::string homeLine() const { return homeLine_; }  // "Built-in", "Reading Desk — Desk", "Desk — not available"
    bool groupsRow() const { return groupsRow_; }
    Rect groupsRect() const;  // the whole Group libraries row (in WebDAV's place): opens the list
    std::string groupsLine() const { return groupsLine_; }  // "2 on · 1 no longer available"
    std::string accountLine() const;  // the account row's second line
    std::string pluginsLine() const;  // "3 on · 1 needs attention"
    bool pluginsDot() const { return pluginsDot_; }  // plugin updates are waiting (Nav::catalog)
    Rect aboutTextRect() const;  // the About row's second line (two lines at most)
    std::string updateLine() const;  // the About row's second line: version, or the last check's result
    // The Downloaded files row's text: the size, or while Remove all waits for its second tap, what
    // it will do (with kept collections: that it stops keeping them, so nothing comes back unasked).
    std::string storageLine() const;
    static TextStyle storageStyle(bool confirming);
    Rect storageTextRect() const;

private:
    void load(Nav&);
    void loadHome(Nav&);
    bool hasReadyUpdate() const;
    Config config_;
    std::function<Config()> configFn_;
    std::function<void(Nav&)> changeAccount_;
    Updater* updater_ = nullptr;
    std::function<void(Nav&)> openUpdate_;
    std::function<std::optional<std::string>()> pendingUpdate_;
    PluginHostFn plugins_;
    PluginsOff pluginsOff_;  // why plugins aren't running, shown in Settings → Plugins
    bool checking_ = false;
    bool pluginsDot_ = false;
    std::string updateResult_;
    int interval_ = 10;
    int flashEvery_ = 6;
    bool allOffline_ = false;
    std::string readTag_;
    bool confirmRemove_ = false;
    int64_t downloadedBytes_ = 0;
    int keptCount_ = 0;  // collections kept downloaded (keptCountFor)
    bool groupsRow_ = false;
    std::string groupsLine_;
    bool homeRow_ = false;
    std::string homeLine_;
    std::optional<uint64_t> homeVersion_;  // the plugin entries' version when the Home row was read
};

}  // namespace zk
