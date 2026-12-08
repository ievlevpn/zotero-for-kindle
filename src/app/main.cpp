// The Zotero app: opens the library database, starts the background sync, runs the screens.
//   zotero                         run (Kindle or desktop window)
//   zotero --color-test            draw the Colorsoft test card through each color path and waveform (docs/colorsoft-test.md)
//   zotero --plugins-dir DIR       (desktop) use DIR as the plugins folder; plugin logs go to stderr; a changed main.js reloads
//          [--enable-plugin ID]... (desktop, with --plugins-dir) turn these plugins on in DIR
//   zotero --screenshot home|library|collections|notes|settings OUT.png [--db PATH] [--device pw5|scribe|kt4] [--landscape]
//          (also reader:KEY[:page][:menus]; preview:FILE[:page][:menus] [--title T]; desktop, dev only:
//          plugin:ID:SCREEN[:page] with --plugins-dir DIR, its items blocks read from --db;
//          home --home ID/SCREEN with --plugins-dir DIR: Home with that plugin screen as its body,
//          drawn by the app's own Home once the plugin's first tree came)
//                                                  render a screen to a PNG and exit; also library:filter,
//                                                  collections:group:<id>, settings:groups[:remove:<id>|:off:<id>],
//                                                  reader:<attachment>[:page][:menus|:annotation:<key>]

#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <thread>

#include "app/accounts.h"
#include "app/app.h"
#include "app/account_switch.h"
#include "app/account_ui.h"
#include "app/session.h"
#include "app/color_test.h"
#include "docs/fonts.h"
#include "app/paths.h"
#include "app/home_tree.h"
#include "app/lifecycle.h"
#include "app/plugin_background.h"
#include "app/plugin_events.h"
#include "app/plugin_watch.h"
#include "app/settings_store.h"
#include "app/stall_watchdog.h"
#include "platform/device_profile.h"
#include "ui/metrics.h"
#include "update/version.h"
#include "app/startup.h"
#include "core/log.h"
#include "net/errors.h"
#include "net/http.h"
#include "platform/display.h"
#include "platform/keyboard.h"
#include "platform/lipc.h"
#include "platform/power.h"
#include "screens/account_error.h"
#include "screens/collections.h"
#include "screens/group_libraries.h"
#include "screens/home.h"
#include "screens/library.h"
#include "screens/notes.h"
#include "screens/item_source.h"
#include "screens/open_flow.h"
#include "screens/reader.h"
#include "docs/engine_factory.h"
#include "screens/search.h"
#include "screens/settings.h"
#include "screens/setup.h"
#include "screens/sync_status.h"
#include "store/db.h"
#include "store/library.h"
#include "sync/config.h"
#include "sync/null_sync.h"
#include "screens/update_screen.h"
#include "sync/sync_service.h"
#include "ui/paint.h"
#include "ui/text.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include "update/install.h"
#include "update/release_key.h"
#include "platform/scaled_display.h"
#include "app/catalog_service.h"
#include "catalog/install.h"
#include "plugins/host.h"
#include "plugins/safe_mode.h"
#include "screens/plugins.h"
#include "app/previews.h"
#include "update/update_notice.h"
#include "update/updater.h"

using namespace zk;

namespace {

int64_t wallMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// The engines' data and fonts (the device's). crengine's document cache is the open account's
// (AccountSession::engineEnv); without one (the screenshot tools, the plugins' full text) none.
#ifdef ZK_KINDLE
const char* kCaBundle = "/mnt/us/zotero/share/cacert.pem";
const EngineEnv kEngineEnv{"/mnt/us/zotero/share/crengine", readingFontDirs(), ""};
#else
const char* kCaBundle = "";
const EngineEnv kEngineEnv{"third_party/crengine/cr3gui/data", readingFontDirs(), ""};
#endif

bool envFlag(const char* name) {
    const char* v = std::getenv(name);
    return v && std::string(v) == "1";
}

// --plugins-dir (desktop): plugins are developed in a folder of the author's choosing; their logs
// are also written to stderr, and a changed main.js reloads that plugin (PluginWatcher).
bool gPluginDevLoop = false;
std::vector<std::string> gEnablePlugins;  // --enable-plugin <id>, developer mode only
std::string gShotPluginsDir;              // --screenshot plugin:… (desktop): the --plugins-dir to load from
std::string gShotTitle;                   // --screenshot preview:… --title T: the previewed document's title
std::string gShotHome;                    // --screenshot home --home ID/SCREEN (desktop): the plugin body to draw
double gShotScale = 1.0;                  // --screenshot ... --scale 1.2|1.35 (desktop): UI scale factor

// The plugin host's settings for this run (safe mode decides whether start() is called at all).
PluginHostDeps pluginHostDeps(const Paths& paths, const PluginAccount& account) {
    PluginHostDeps d;
    d.pluginsDir = paths.pluginsDir;
    d.account = account;
    d.pluginDataRoots = [paths] { return pluginDataRoots(paths); };  // Remove deletes its data in every account
    d.engineEnv = kEngineEnv;
    d.crashMarker = paths.pluginsDir + "/.running";
    d.appVersion = appVersion();
    d.makeHttp = [] { return std::make_unique<CurlHttp>(kCaBundle); };
    d.loadEagerly = gPluginDevLoop;
    if (gPluginDevLoop)
        d.logSink = [](const std::string& id, const std::string& line) {
            std::string text = line;
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
            std::fprintf(stderr, "[plugin %s] %s\n", id.c_str(), text.c_str());
        };
    return d;
}

// The lifecycle talks to whichever sync is current (none before Setup, the service after).
class CurrentSync final : public SyncControl {
public:
    explicit CurrentSync(App& app) : app_(app) {}
    void syncNow() override { app_.sync().syncNow(); }
    void pushSoon() override { app_.sync().pushSoon(); }
    void syncWhenOnline() override { app_.sync().syncWhenOnline(); }
    void openBook(const std::string& i, const std::string& a) override { app_.sync().openBook(i, a); }
    void setAllHighlightsOffline(bool on) override { app_.sync().setAllHighlightsOffline(on); }
    void removeDownloads() override { app_.sync().removeDownloads(); }
    void setIntervalMinutes(int m) override { app_.sync().setIntervalMinutes(m); }
    void setScribbleSyncMode(int mode) override { app_.sync().setScribbleSyncMode(mode); }
    bool poll(SyncEvent& e) override { return app_.sync().poll(e); }
    bool busy() const override { return app_.sync().busy(); }
    void downloadKept() override { app_.sync().downloadKept(); }
    std::optional<KeptStatus> keptStatus(const std::string& k) const override { return app_.sync().keptStatus(k); }
    void removeLibrary(int64_t lib, bool evenUnsent) override { app_.sync().removeLibrary(lib, evenUnsent); }

private:
    App& app_;
};

class NullKeyboard final : public Keyboard {
public:
    void show() override {}
    void hide() override {}
    Rect bounds() const override { return {}; }
};

int screenshot(std::string screen, const std::string& out, const std::string& dbPath) {
    Db db = Db::open(dbPath);
    Library lib(db);
    NullSync sync;
    SyncStatus status;
    std::unique_ptr<Screen> s;
    if (screen == "home") s = std::make_unique<HomeScreen>(status, HomeActions{}, wallMs);
    if (screen == "setup") {
        auto st = std::make_unique<SetupScreen>(
            Config{}, false, defaultPaths().configDir, [](Config&, std::string*) { return UserError{}; },
            [](const Config&, Nav&) {});
        st->setPreviewPair("http://192.168.1.42:8473", "http://192.168.1.42:8473/#dGVzdHBhaXJrZXkxMjM0NTY", "K7X-9M2");
        s = std::move(st);
    }
    if (screen == "library") s = std::make_unique<LibraryScreen>(nullptr);
    if (screen == "collections") s = std::make_unique<CollectionsScreen>(nullptr);
    if (screen == "notes") s = std::make_unique<NotesScreen>();
    if (screen == "settings") s = std::make_unique<SettingsScreen>(loadConfig(defaultPaths().configDir).value_or(Config{}),
                                                                   [](Nav&) {});
    // What to do once shown (a sheet opened, a row tapped), as a finger would.
    std::function<void(Nav&)> then;
    auto tapOn = [&](Rect r, Nav& n) { s->onGesture(Gesture{GestureType::Tap, r.center(), r.center()}, n); };
    if (screen == "library:filter") {
        s = std::make_unique<LibraryScreen>(nullptr);
        then = [&](Nav& n) { tapOn(LibraryScreen::filterButtonRect(), n); };
    }
    if (screen.rfind("collections:group:", 0) == 0)  // a group library's own list
        if (auto g = lib.libraryInfo(std::atoll(screen.c_str() + 18))) s = std::make_unique<CollectionScreen>(*g, nullptr);
    if (screen.rfind("settings:groups", 0) == 0) {  // Settings → Group libraries; :remove:<id> / :off:<id> taps that row's
        auto g = std::make_unique<GroupLibrariesScreen>();
        GroupLibrariesScreen* groups = g.get();
        s = std::move(g);
        const size_t colon = screen.find(':', 16);
        if (colon != std::string::npos) {
            const std::string what = screen.substr(16, colon - 16);
            const int64_t id = std::atoll(screen.c_str() + colon + 1);
            then = [groups, what, id, tapOn](Nav& n) {
                for (size_t i = 0; i < groups->rows().size(); ++i)
                    if (groups->rows()[i].group.id == id) tapOn(what == "off" ? groups->toggleRect(i) : groups->removeRect(i), n);
            };
        }
    }
#ifndef ZK_KINDLE
    // Dev only. plugin:<id>:<screen>[:page] (with --plugins-dir): a plugin's screen as its render
    // draws it, the plugin loaded by a host of its own over the --db library.
    if (screen.rfind("plugin:", 0) == 0) {
        const size_t a = screen.find(':', 7);
        const std::string id = screen.substr(7, a == std::string::npos ? std::string::npos : a - 7);
        const size_t b = a == std::string::npos ? a : screen.find(':', a + 1);
        const std::string screenId = a == std::string::npos ? "main" : screen.substr(a + 1, b == std::string::npos ? b : b - a - 1);
        if (gShotPluginsDir.empty()) {
            log(LogLevel::Error, "%s: needs --plugins-dir", screen.c_str());
            return 2;
        }
        return pluginScreenshot(gShotPluginsDir, dbPath, kEngineEnv, appVersion(), id, screenId,
                                b == std::string::npos ? 0 : std::atoi(screen.c_str() + b + 1), out, gShotScale);
    }
    // home --home <id>/<screen> (with --plugins-dir): Home with that plugin screen as its body.
    if (screen == "home" && !gShotHome.empty()) {
        const size_t slash = gShotHome.find('/');
        if (gShotPluginsDir.empty() || slash == std::string::npos) {
            log(LogLevel::Error, "--home %s: needs --plugins-dir and ID/SCREEN", gShotHome.c_str());
            return 2;
        }
        return homeScreenshot(gShotPluginsDir, dbPath, kEngineEnv, appVersion(), gShotHome.substr(0, slash),
                              gShotHome.substr(slash + 1), out, gShotScale);
    }
#endif
    ReaderScreen* reader = nullptr;
    // preview:<file>[:page][:menus] (--title T) — a document opened as zk.reader.open's preview,
    // through a preview cache of its own.
    std::string previewDir;
    std::error_code ec_;
    if (screen.rfind("preview:", 0) == 0) {
        std::string spec = screen.substr(8), file = spec;
        const size_t colon = spec.find(':');
        if (colon != std::string::npos) file = spec.substr(0, colon);
        previewDir = (std::filesystem::temp_directory_path() / ("zk-preview-shot-" + std::to_string(::getpid()))).string();
        PreviewCache cache(previewDir, wallMs);
        const std::string part = cache.partPath("shot");
        std::error_code ec;
        std::filesystem::copy_file(file, part, std::filesystem::copy_options::overwrite_existing, ec);
        std::ifstream in(part, std::ios::binary);
        std::string head(1024, '\0');
        in.read(head.data(), 1024);
        head.resize(static_cast<size_t>(in.gcount()));
        const PreviewType type = sniffPreviewType("", head);
        std::string err;
        auto e = ec ? std::nullopt
                    : cache.add("shot", part, type, gShotTitle.empty() ? std::filesystem::path(file).stem().string() : gShotTitle, &err);
        if (!e || type == PreviewType::Unknown) {
            log(LogLevel::Error, "%s: can't preview it %s", screen.c_str(), err.c_str());
            return 2;
        }
        auto r = previewReader(*e, kEngineEnv, 6, nullptr);
        r->setPreview({"", "https://arxiv.org/pdf/shot", {}, {}});
        reader = r.get();
        s = std::move(r);
        screen = "reader:" + spec;  // the page and menus are read below
    }
    // reader:<attachmentKey>[:page][:menus] — a downloaded book, as the reader shows it.
    int readerPage = -1;
    bool readerMenus = false;
    std::string readerAnnotation;
    if (screen.rfind("reader:", 0) == 0) {
        const bool preview = reader != nullptr;
        std::vector<std::string> parts;
        for (size_t at = 0, next; at <= screen.size(); at = next + 1) {
            next = screen.find(':', at);
            if (next == std::string::npos) next = screen.size();
            parts.push_back(screen.substr(at, next - at));
        }
        auto att = preview ? std::nullopt : lib.attachment(parts.size() > 1 ? parts[1] : "");
        auto row = att ? lib.rowFor(att->parentKey.empty() ? att->key : att->parentKey, att->key) : std::nullopt;
        if (!preview && (!att || att->localPath.empty() || !row)) {
            log(LogLevel::Error, "%s: not a downloaded attachment", screen.c_str());
            return 2;
        }
        if (parts.size() > 2 && !parts[2].empty()) readerPage = std::atoi(parts[2].c_str());
        readerMenus = parts.size() > 3 && parts[3] == "menus";
        if (parts.size() > 4 && parts[3] == "annotation") readerAnnotation = parts[4];  // tapped: its bar
        if (!preview) {
        auto r = std::make_unique<ReaderScreen>(*row, att->localPath,
                                                att->contentType == "application/pdf" ? DocType::Pdf : DocType::Epub, [] {
                                                    return std::make_unique<RenderWorker>([](DocType t) {
                                                        UserError err;
                                                        return loadEngine(t, kEngineEnv, &err);
                                                    });
                                                },
                                                6);
        reader = r.get();
        s = std::move(r);
        }
    }
    if (!s) {
        log(LogLevel::Error, "unknown screen %s", screen.c_str());
        return 2;
    }
    struct ShotNav final : Nav {
        Library& lib;
        SyncControl& syncRef;
        NullKeyboard kb;
        DeviceSettings dev{""};
        explicit ShotNav(Library& l, SyncControl& s) : lib(l), syncRef(s) {}
        void push(std::unique_ptr<Screen>) override {}
        void pop() override {}
        void switchTab(int) override {}
        void damage(Rect, Waveform) override {}
        void redrawAll(Waveform) override {}
        SyncControl& sync() override { return syncRef; }
        Library& library() override { return lib; }
        DeviceSettings& device() override { return dev; }
        Keyboard& keyboard() override { return kb; }
        int64_t nowMs() const override { return 0; }
        void quit() override {}
        void toast(const std::string&) override {}
        const Screen* top() const override { return nullptr; }
    } nav(lib, sync);
    s->onShow(nav);
    if (then) then(nav);
    if (reader) {
        auto wait = [&](const std::function<bool()>& done) {
            for (int i = 0; i < 1500 && !done(); ++i) {
                reader->onTick(nav);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };
        wait([&] { return reader->ready() || reader->error(); });
        if (readerPage >= 0) {
            reader->turnTo(readerPage);
            wait([&] { return reader->page() == readerPage; });
        }
        if (readerMenus) reader->onGesture(Gesture{GestureType::Tap, {metrics().width / 2, metrics().height / 2}, {}}, nav);
        if (auto a = readerAnnotation.empty() ? std::nullopt : lib.annotation(readerAnnotation)) {
            auto box = [&]() -> std::optional<Rect> {
                for (const auto& h : reader->highlights())
                    if (h.annotationKey == a->key) return h.rect;
                return std::nullopt;
            };
            if (readerPage < 0) reader->jumpToAnnotation(*a);
            wait([&] { return box().has_value(); });
            if (auto r = box()) reader->onGesture(Gesture{GestureType::Tap, r->center(), r->center()}, nav);
        }
        Canvas c(metrics().width, metrics().height);
        s->draw(c);
        const bool ok = cairo_surface_write_to_png(c.surface(), out.c_str()) == CAIRO_STATUS_SUCCESS;
        s.reset();
        RenderWorker::waitForAll(3000);
        if (!previewDir.empty()) std::filesystem::remove_all(previewDir, ec_);
        return ok ? 0 : 1;
    }
    Canvas c(metrics().width, metrics().height);
    s->draw(c);
    if (s->showsTabBar())
        drawTabBar(c.cr(), {0, metrics().height - kTabBarH, metrics().width, kTabBarH}, {"Home", "Library", "Collections", "Notes"},
                   screen.rfind("library", 0) == 0 ? 1 : screen.rfind("collections", 0) == 0 ? 2 : screen == "notes" ? 3 : 0);
    return cairo_surface_write_to_png(c.surface(), out.c_str()) == CAIRO_STATUS_SUCCESS ? 0 : 1;
}

// Detects Kindle's global Display Size (Standard vs Large) for Settings → Display → Text & UI size: Auto.
double detectSystemUiScale(Lipc& lipc) {
    if (const char* env = std::getenv("ZK_UI_SCALE"); env && *env) {
        std::string v(env);
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (v == "large") return 1.2;
        if (v == "larger") return 1.35;
        if (v == "standard") return 1.0;
        try {
            const double d = std::stod(v);
            if (d >= 1.0 && d <= 1.5) return d;
        } catch (...) {
        }
    }
    if (const std::string m = lipc.get("com.lab126.winmgr", "largeMode"); m == "1" || m == "true" || m == "TRUE") return 1.2;
    std::ifstream prefs("/var/local/java/prefs/com.amazon.ebook.framework.prefs");
    std::string line;
    while (std::getline(prefs, line)) {
        std::string low = line;
        for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (low.find("large_mode=true") != std::string::npos || low.find("largemode=true") != std::string::npos ||
            low.find("displaysize=large") != std::string::npos || low.find("layout.size=large") != std::string::npos)
            return 1.2;
    }
    return 1.0;
}

}  // namespace

int main(int argc, char** argv) {
    log(LogLevel::Info, "zotero %s starting (backend=%s)", appVersionStr(), ZK_BACKEND);
    addFontDir(fontDir());
    Paths paths = defaultPaths();
    // A session of days (the Kindle sleeps, the app stays) would otherwise grow the log without
    // limit: the launcher's 1 MB cap, kept within a session too (only while stderr is that file).
    setLogRotation(paths.logDir + "/zotero.log", 1 << 20);
#ifndef ZK_KINDLE
    // --plugins-dir <dir>: the plugins folder to use instead of the app's own (the developer loop).
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--plugins-dir")) {
            paths.pluginsDir = argv[i + 1];
            gPluginDevLoop = true;
        }
    // --enable-plugin <id> (repeatable, with --plugins-dir): the author turns a plugin on, as with
    // Turn on in Settings → Plugins, without tapping through.
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--enable-plugin")) gEnablePlugins.push_back(argv[i + 1]);
    if (!gEnablePlugins.empty() && !gPluginDevLoop) {
        std::fprintf(stderr, "--enable-plugin needs --plugins-dir\n");
        return 2;
    }
#endif
    if (argc > 1 && !std::strcmp(argv[1], "--reset-system-ink")) {  // the launcher, after a crash
        displayResetSystemInk();
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--version")) {
        std::printf("zotero-for-kindle %s (%s)\n", appVersionStr(), ZK_BACKEND);
        return 0;
    }
    // --device pw5|scribe|kt4: the window to imitate (the desktop; and --screenshot on any build).
    // kt4: the desktop window is the KT4's screen (600×744 at 167 ppi), shrunk to as on the device.
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--device")) {
            const char* d = argv[i + 1];
            setMetrics(!std::strcmp(d, "scribe") ? kScribe : !std::strcmp(d, "kt4") ? kKt4 : kPw5);
        }
    // --landscape (with --screenshot): the device's window turned, as measured on it.
    for (int i = 1; i < argc; ++i)
        if (!std::strcmp(argv[i], "--landscape")) {
            Metrics m = metrics();
            const bool scribe = m.device == kScribe.device;
            m.width = scribe ? 2480 : 1648;
            m.height = scribe ? 1759 : 1135;
            setMetrics(m);
        }
    if (argc > 1 && !std::strcmp(argv[1], "--list-fonts")) {  // what Display offers, and how long finding it takes
        const auto t0 = std::chrono::steady_clock::now();
        const auto fonts = readingFonts(readingFontDirs());
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        for (const auto& f : fonts) std::printf("%s\n", f.c_str());
        std::printf("%zu families in %.0f ms\n", fonts.size(), ms);
        return 0;
    }
    if (argc > 1 && !std::strcmp(argv[1], "--color-test")) {  // the Colorsoft device test (docs/colorsoft-test.md)
        auto display = makeDisplay();
        return runColorTest(*display, [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); });
    }
    for (int i = 1; i + 1 < argc; ++i) {
        if (!std::strcmp(argv[i], "--title")) gShotTitle = argv[i + 1];
        if (!std::strcmp(argv[i], "--home")) gShotHome = argv[i + 1];
        if (!std::strcmp(argv[i], "--scale")) gShotScale = std::atof(argv[i + 1]);
    }
#ifndef ZK_KINDLE
    if (gPluginDevLoop) gShotPluginsDir = paths.pluginsDir;
#endif
    if (argc > 3 && !std::strcmp(argv[1], "--screenshot")) {
        std::string db = paths.dbPath;  // an install from before accounts; else the active account's
        if (const auto a = readAccounts(paths.accountsFile()); a && a->active > 0) db = accountPaths(paths, a->active).dbPath;
        if (argc > 5 && !std::strcmp(argv[4], "--db")) db = argv[5];
        return screenshot(argv[2], argv[3], db);
    }

    // Before any database is opened: a single-account install moves into the account layout. Cut
    // short, nothing is opened (the next start resumes it): the error screen says why.
    std::string why, startError, startErrorTitle;
    std::optional<int64_t> activeAccount = openAccountLayout(paths, &why);
    if (!activeAccount) {
        startErrorTitle = "Can't move the library";
        startError = "Moving the library to its new place on the Kindle stopped part-way: " + why;
    }
    DeviceSettings device(paths.deviceSettingsFile);  // the Kindle's settings, whichever account is open
    // The app's library while no account is open (Setup, the error screen): empty, in memory.
    Db noAccountDb = Db::open(":memory:");
    Library noAccountLib(noAccountDb);
    auto lipc = makeLipc();
    KeepAwake keepAwake(*lipc);
    auto keyboard = makeKeyboard(*lipc);

    Startup startup;
    if (startError.empty()) startup = startupConfig(paths);  // (it takes in a dropped config.json)
    if (startup.dropped == Startup::Dropped::Added && activeAccount)  // opened if none else could be
        if (const auto st = readAccounts(paths.accountsFile())) activeAccount = st->active;
#ifndef ZK_KINDLE
    if (!startup.config)
        if (auto c = configFromEnvFile("local/credentials.env"); c && c->userId > 0 && !c->apiKey.empty()) startup.config = c;
#endif
    std::optional<Config> config = startup.config;

    // What each account's session (its library, sync, plugin data and caches) is opened with.
    SessionDeps sessionDeps;
    sessionDeps.makeHttp = [] { return std::make_unique<CurlHttp>(kCaBundle); };
    sessionDeps.keepAwake = &keepAwake;
    sessionDeps.wallMs = wallMs;
    sessionDeps.pluginDataInPluginsDir = gPluginDevLoop;  // the developer loop: the author's own folder
    std::unique_ptr<Display> display = makeDisplay();
    display->setColorScreen(loadSettings(noAccountLib, device).colorScreen);  // Display → Color (a device key)
    {
        // The window, device and ppi everything lays out from (Plan 6).
        const DeviceProfile profile = profileFor(display->deviceName(), display->ppi());
        log(LogLevel::Info, "device: %s, %d ppi, window %dx%d at (%d,%d)", profile.name.c_str(), profile.ppi,
            display->width(), display->height(), display->origin().x, display->origin().y);
        double scale = 1.0;
        if (profile.ppi > 0 && profile.ppi != 300) {  // laid out at 300 ppi, shrunk onto the screen
            scale = profile.ppi / 300.0;
            display = std::make_unique<ScaledDisplay>(std::move(display), scale);
            log(LogLevel::Info, "UI at 300 ppi shrunk to %d ppi: window %dx%d", profile.ppi, display->width(),
                display->height());
        }
        setMetrics({display->width(), display->height(), display->origin(), profile.ppi, profile.name, scale,
                    display->colorCaps().panel});
    }
    NullSync nullSync;
    App app(*display, noAccountLib, nullSync, *keyboard);
    app.setDeviceSettings(device);
    {
        const double autoScale = detectSystemUiScale(*lipc);
        app.setAutoUiScale(autoScale);
        const int savedUi = loadSettings(noAccountLib, device).uiScale;
        const double eff = uiScaleFactor(savedUi, autoScale);
        app.setUiScale(eff);
        if (eff != 1.0 || autoScale != 1.0)
            log(LogLevel::Info, "UI scale: setting %d, auto %.2fx -> %.2fx", savedUi, autoScale, eff);
    }
    // The open account (spec: multiple accounts, The account session): opened, left and closed only
    // by the switcher — at startup, on a switch, at exit. App reaches it through setSession.
    SwitcherDeps switcherDeps;
    switcherDeps.paths = paths;
    switcherDeps.device = &device;
    switcherDeps.session = sessionDeps;
    auto credentialsOf = [&paths, &config](int64_t userId) -> std::optional<Config> {
        if (auto c = loadCredentials(paths, userId)) return c;
        if (config && config->userId == userId) return config;  // (desktop) local/credentials.env
        return std::nullopt;
    };
    switcherDeps.credentials = credentialsOf;
    // The account screens' side (Settings → Accounts, Home's chip, the PIN pad and the lock), made
    // just below: an account with a PIN opens only once its PIN pad says so.
    std::unique_ptr<AccountsUi> accountsUi;
    // Declared before the switcher, so destroyed after it: a session it stops at exit (or while
    // unwinding) still finds the plugin host and the listening flag it was started with.
    std::atomic<bool> pluginsListening{false};
    std::unique_ptr<PluginHost> plugins;
    switcherDeps.unlock = [&accountsUi](int64_t userId, std::function<void(bool)> done) { accountsUi->unlock(userId, std::move(done)); };
    AccountSwitcher switcher(app, switcherDeps);
    // The open account's engines (its crengine cache), for the readers made from now on.
    auto readerEnv = [&switcher] {
        const AccountSession* s = switcher.session();
        return s ? s->engineEnv(kEngineEnv) : kEngineEnv;
    };
    // pluginsListening (declared above the switcher): some plugin is on and running — only then do
    // the screens and the sync worker build events for plugins (kept by the poll hook; read on both
    // threads). Outlives the sync service.
    SyncStatus status;
    OpenFlow flow(wallMs);
    // Updates (Plan 7): only when the user asks, from Settings. <appDir>/update-feed (one URL)
    // points at a test feed instead of GitHub. The backup: the account list and every account's
    // library, the open one first (only it when space is short); a library still in the old place
    // (no account yet) too.
    InstallPaths installPaths;
    installPaths.appDir = paths.appDir;
    installPaths.launcherPath = paths.launcherPath;
    installPaths.configFile = paths.configFile();
    installPaths.dbPath = defaultPaths().dbPath;  // before accounts: paths.dbPath is the active account's
    installPaths.accountsFile = paths.accountsFile();
    installPaths.libraries = [paths] {
        std::vector<AccountLibrary> out;
        const auto st = readAccounts(paths.accountsFile());
        if (!st) return out;
        std::vector<AccountEntry> list = st->accounts;
        std::stable_sort(list.begin(), list.end(), [](const AccountEntry& a, const AccountEntry& b) { return a.order < b.order; });
        std::stable_partition(list.begin(), list.end(), [&](const AccountEntry& e) { return e.userId == st->active; });
        for (const AccountEntry& e : list) out.push_back({e.userId, accountPaths(paths, e.userId).dbPath});
        return out;
    };
    // An update counts as good after 60 s in front (confirmed at the next background) or a clean
    // end; until then the launcher can go back, also after a Kindle shutdown or restart (install.h).
    UpdateConfirm updateConfirm(installPaths, appVersion());
    UpdaterConfig updaterConfig;
    updaterConfig.makeHttp = [] { return std::make_unique<CurlHttp>(kCaBundle); };
    updaterConfig.publicKey = kReleasePublicKey;
    updaterConfig.paths = installPaths;
    updaterConfig.current = appVersion();
    if (!paths.appDir.empty()) {
        std::ifstream feed(paths.appDir + "/update-feed");
        std::string url;
        if (feed >> url) {
            updaterConfig.feedUrl = url;
            log(LogLevel::Warn, "update: test feed %s", url.c_str());
        }
    }
    Updater updater(updaterConfig);
    // Plugins: one thread for all of them (src/plugins/host.h), started for the open account once
    // the first screen is drawn (AccountSession::startServices) and stopped with it. Its events are
    // routed every loop iteration. An update's install stops it (the library is backed up
    // meanwhile); a failed install makes a new one.
    // Safe mode (plugins/safe_mode.h): decided before the host reads its state. Off: the host still
    // scans (Settings → Plugins lists what is installed) but never starts, so no plugin code runs.
    const SafeModeDecision safeMode = decideSafeMode(paths.pluginsDir, envFlag("ZK_NO_PLUGINS"));
    const bool pluginsOff = safeMode.pluginsOff;
    if (pluginsOff)
        log(LogLevel::Warn, "plugins: off (%s)", safeMode.automatic ? "the app stopped twice" : "OFF file or launcher");
    catalog::repairInterrupted(paths.pluginsDir);  // a swap the app was killed in: before the host scans
    plugins = std::make_unique<PluginHost>(pluginHostDeps(paths, PluginAccount{}));  // bound to an account as it opens
    if (gPluginDevLoop) {  // say what is on, and why each other plugin won't run
        for (const auto& line : enablePluginsForDev(*plugins, gEnablePlugins)) std::fprintf(stderr, "%s\n", line.c_str());
        for (const auto& line : devLoopNotes(plugins->status(), appVersion())) std::fprintf(stderr, "%s\n", line.c_str());
        if (pluginsOff) std::fprintf(stderr, "plugins are off: %s\n", safeMode.automatic ? "the app stopped twice in a row" : "the OFF file or ZK_NO_PLUGINS");
    }
    PluginEvents pluginEvents(plugins.get());
    pluginEvents.setRunning(!pluginsOff);  // safe mode: plugin screens show their error at once
    pluginEvents.setRefusing([&switcher] { return switcher.busy(); });  // nothing over the Switching screen
    // Events from the screens, and what a sync brought in, go to the host's queue (never waiting
    // for JavaScript). Not while the host is stopped for an update's install.
    bool pluginsRunning = true;
    FnPluginSink pluginSink(
        [&](PluginEvent e) {
            if (plugins && pluginsRunning && !pluginsOff) plugins->dispatch(std::move(e));
        },
        [&] { return pluginsListening.load(std::memory_order_relaxed); });
    auto updateListening = [&] {
        pluginsListening.store(plugins && pluginsRunning && !pluginsOff && plugins->anyEnabled(), std::memory_order_relaxed);
    };
    updateListening();
    app.setPluginSink(pluginSink);
    // Where plugins show in the app's screens (the reader's More…, item details, Home's launcher).
    pluginEvents.attach(app);
    app.setPluginEntries(&pluginEvents);
    // After a successful sync, plugins' background tasks run (the host allows each one once an
    // hour) inside a keep-awake hold of the screen thread's: see app/plugin_background.h.
    BackgroundRound backgroundRound(
        keepAwake,
        [&](uint64_t round) {
            if (plugins && pluginsRunning && !pluginsOff) plugins->runBackground(round);
            else backgroundRound.done(round);
        },
        [&] {
            if (plugins && pluginsRunning && !pluginsOff) plugins->cancelBackground();
        },
        [&] {  // not while the app knows it is offline; not when no plugin has a task due
            if (status.hasError() && status.error().kind == ErrorKind::NoWifi) return false;
            return plugins && pluginsRunning && !pluginsOff && plugins->backgroundDue();
        });
    pluginEvents.onBackgroundDone([&](uint64_t round) { backgroundRound.done(round); });
    // zk.reader.open: a document read as a preview, kept in the account's cache/preview, downloaded
    // through the plugin's own net rules (the app's HTTP stack, on the download screen's thread).
    pluginEvents.setPreviewOpener(previewOpener(
        [&switcher]() -> PreviewCache* {
            AccountSession* s = switcher.session();
            return s ? &s->previews() : nullptr;
        },
        [&] { return plugins && pluginsRunning && !pluginsOff ? plugins.get() : nullptr; },
        [&app, &device, &lipc, readerEnv](const PreviewEntry& e) {
            return previewReader(e, readerEnv(), loadSettings(app.library(), device).flashEvery, lipc.get());
        }));
    // The start counts as good after 60 s of running (not at the first screen: plugins start after
    // it); a clean exit counts too. Until then a crash leaves the count for the next start. Only a
    // start with some plugin on was counted; with none on there is nothing to confirm.
    bool startConfirmed = !safeMode.counting;
    if (safeMode.counting) {  // ended by the system (SIGTERM, SIGINT, SIGHUP): not a crash either
        armSafeModeSignalConfirm(paths.pluginsDir);
        auto onEndingSignal = +[](int sig) {
            zk::displayEmergencyExit();
            zk::safeModeEndingSignal(sig);
        };
        for (int sig : {SIGTERM, SIGINT, SIGHUP}) std::signal(sig, onEndingSignal);
    }
    const int64_t startedMs = app.nowMs();
    std::unique_ptr<PluginWatcher> pluginWatch;
    if (gPluginDevLoop)  // a saved main.js reloads its plugin (about a second later)
        pluginWatch = std::make_unique<PluginWatcher>(paths.pluginsDir, [&](const std::string& id) {
            log(LogLevel::Info, "plugins: %s/main.js changed: reloading", id.c_str());
            if (plugins) plugins->reload(id);
        });
    // The plugin catalog (part 3): Get plugins, updates, roll back and remove, on its own worker.
    // It works in safe mode and with OFF too: it is one way out of a bad plugin.
    CatalogConfig catalogConfig;
    catalogConfig.pluginsDir = paths.pluginsDir;
    catalogConfig.makeHttp = [] { return std::make_unique<CurlHttp>(kCaBundle); };
    catalogConfig.feed = catalog::kRegistryFeed;
#ifndef ZK_KINDLE
    if (const char* feed = std::getenv("ZK_PLUGIN_REGISTRY"); feed && *feed) {
        catalogConfig.feed = feed;
        log(LogLevel::Warn, "catalog: test registry %s", feed);
    }
#endif
    catalogConfig.registryKey = kReleasePublicKey;
    catalogConfig.wallMs = wallMs;
    catalogConfig.app = appVersion();
    catalogConfig.host = [&]() -> PluginHost* { return pluginsRunning ? plugins.get() : nullptr; };
    catalogConfig.pluginDataRoots = [paths] { return pluginDataRoots(paths); };
    CatalogService catalogService(catalogConfig);
    app.setCatalog(&catalogService);
    catalogService.start();
    app.setPollHook([&] {
        switcher.tick();  // a switch moves on whatever shows
        if (accountsUi) accountsUi->poll();  // Zotero's word on a key dropped over USB
        updateListening();
        if (!startConfirmed && app.nowMs() - startedMs >= kSafeModeConfirmMs) {
            startConfirmed = true;
            confirmSafeModeStart(paths.pluginsDir);
        }
        pluginEvents.poll(app);
        catalogService.poll();
        backgroundRound.tick(app.nowMs());
        updateConfirm.tick(app.nowMs(), !app.inBackground());
        if (pluginWatch && plugins && pluginsRunning && !pluginsOff) {
            pluginWatch->poll(app.nowMs());
            app.wakeAt(app.nowMs() + 1000);  // the developer loop looks at main.js once a second
        }
        // What waits for time here (the loop otherwise sleeps until input or a worker's wake):
        if (!startConfirmed) app.wakeAt(startedMs + kSafeModeConfirmMs);
        if (backgroundRound.holding()) app.wakeAt(backgroundRound.endsAt());
        if (auto at = updateConfirm.wakeAt(app.nowMs())) app.wakeAt(*at);
    });
    UpdateNotice updateNotice(updater, wallMs);  // "Version X is available": a weekly check after a sync
    updateNotice.alsoCheck([&] { catalogService.check(false); });
    // The open account's sync worker and plugin host (none while plugins are off); the app's sync
    // status and open flow start afresh with them.
    auto startServices = [&] {
        status.reset();
        flow.reset();
        if (AccountSession* s = switcher.session()) s->startServices(app, pluginsOff ? nullptr : plugins.get(), pluginsListening);
    };

    status.setFedByHook(true);
    app.setEventHook([&status, &flow, &updateNotice, &pluginSink, &backgroundRound, &app, &accountsUi](const SyncEvent& e, Nav& nav) {
        status.onEvent(e, app.nowMs());
        flow.onSyncEvent(e, nav);
        accountsUi->onSyncEvent(e);  // when the open account last synced (the account sheet)
        forwardSyncToPlugins(e, pluginSink);
        backgroundRound.onSyncEvent(e, !app.inBackground(), app.nowMs());  // after syncFinished is queued
        updateNotice.poll(nav.device());
        if (e.kind == SyncEvent::Kind::SyncFinished && !e.localOnly) updateNotice.onSyncFinished(nav.device(), !e.error);
    });
    flow.setReaderFactory([&device, &lipc, readerEnv](const ItemRow& row, Nav& nav) -> std::unique_ptr<Screen> {
        auto att = nav.library().attachment(row.attachmentKey);
        if (!att || att->localPath.empty()) return nullptr;
        const DocType type = att->contentType == "application/pdf" ? DocType::Pdf : DocType::Epub;
        return std::make_unique<ReaderScreen>(
            row, att->localPath, type,
            [env = readerEnv()] {
                return std::make_unique<RenderWorker>([env](DocType t) {
                    UserError err;
                    return loadEngine(t, env, &err);
                });
            },
            loadSettings(nav.library(), device).flashEvery, lipc.get());
    });
    auto openItem = [&flow, &app](const ItemRow& r) { flow.open(r, app); };
    // `items` blocks on plugin screens read the library as the app's own lists do; a tap opens the item.
    const ItemTap itemTap{[&flow, &app](const ItemRow& r, std::function<void(const std::string&)> done) {
        flow.open(r, app, std::nullopt, std::move(done));
    }};
    // Bound to the open account (bindSession): what plugin screens' `items` blocks read, and Home's
    // body written by a plugin (Settings → Home), whose last tree is kept in the account's state so
    // the first frame of the next start shows it (plugins load after the first screen).
    std::unique_ptr<LibraryItemSource> pluginItems;
    std::unique_ptr<PluginHome> pluginHome;
    auto unbindSession = [&] {
        pluginHome.reset();  // Home's body writes its last tree into the account's state
        pluginItems.reset();
        pluginEvents.setItemUi(nullptr, itemTap);
    };
    auto bindSession = [&] {
        unbindSession();
        AccountSession* s = switcher.session();
        if (!s) return;
        pluginItems = std::make_unique<LibraryItemSource>(s->library(), flow.statusFn(), wallMs);
        pluginEvents.setItemUi(pluginItems.get(), itemTap);
        pluginHome = std::make_unique<PluginHome>(pluginEvents, s->homeTree(),
                                                  [&app, &device] { return loadSettings(app.library(), device).homeScreen; },
                                                  pluginItems.get(), itemTap);
    };
    // zk.library.open: the item, the file asked for, or the file an annotation is in, opened at it
    // (itemToOpen). The promise follows OpenFlow's outcome.
    pluginEvents.setItemOpener([&flow](App& a, const ItemRef& ref, std::optional<std::string> attachment,
                                       std::optional<std::string> annotation, std::function<void(const std::string&)> answer) {
        std::string why;
        auto target = itemToOpen(a.library(), ref, attachment, annotation, &why);
        if (!target) return answer(why);
        flow.open(target->row, a, std::move(target->at), std::move(answer));
    });
    std::function<std::unique_ptr<Screen>(const Config&, bool, bool)> makeSetup;
    auto pushUpdateScreen = [&](Nav& nav) {
        nav.push(std::make_unique<UpdateScreen>(
            updater,
            [&] {  // installing backs up the library: no sync and no plugin writing to it meanwhile
                pluginsRunning = false;
                pluginEvents.setRunning(false);
                backgroundRound.abandon();
                catalogService.cancel();
                catalogService.wait();
                if (AccountSession* s = switcher.session()) s->stopServices();  // the host and the sync worker (the library stays open)
                if (plugins) plugins->stop();
                pluginEvents.rebind(nullptr, app);  // its questions go, unanswered
            },
            &keepAwake,
            [&] {  // the install failed and changed nothing
                catalogService.cancel();  // a plugin download in flight ends now...
                catalogService.wait();    // ...and its worker may still use the old host
                plugins.reset();
                const AccountSession* s = switcher.session();
                plugins = std::make_unique<PluginHost>(pluginHostDeps(paths, s ? s->pluginAccount() : PluginAccount{}));
                pluginEvents.rebind(plugins.get(), app);
                pluginsRunning = true;
                pluginEvents.setRunning(!pluginsOff);
                startServices();  // the sync worker, and the new host for the account
            }));
    };
    auto pendingUpdate = [&]() -> std::optional<std::string> {
        const auto v = updateNotice.pending(device);
        return v ? std::optional<std::string>(v->str()) : std::nullopt;
    };
    // The automatic case's Home notice stays until the user has seen Settings → Plugins.
    bool safeNotice = safeMode.automatic;
    std::string pluginsOffReason;
    if (pluginsOff)
        pluginsOffReason = safeMode.automatic ? "Plugins are off: the app stopped while they were running. Turn on the ones you trust, then restart Zotero."
                           : envFlag("ZK_NO_PLUGINS") ? "Plugins are off: ZK_NO_PLUGINS is set"
                                                      : "Plugins are off: the OFF file is in the plugins folder";
    const PluginsOff pluginsOffInfo{pluginsOffReason, [&safeNotice] { safeNotice = false; }};
    auto makeSettings = [&]() -> std::unique_ptr<Screen> {
        auto s = std::make_unique<SettingsScreen>(
            config.value_or(Config{}), [&](Nav& nav) { nav.push(std::make_unique<AccountsScreen>(*accountsUi)); }, &updater,
            pushUpdateScreen,
            pendingUpdate,
            // Settings → Plugins: the host of the moment (none while an update installs; a failed
            // install makes a new one, so the screens ask each time instead of keeping a pointer).
            [&]() -> PluginHost* { return pluginsRunning ? plugins.get() : nullptr; }, pluginsOffInfo);
        s->setConfigProvider([&] { return config.value_or(Config{}); });
        return s;
    };
    auto openSettings = [&] { app.push(makeSettings()); };
    auto makeHome = [&]() {
        HomeActions home;
        home.openSearch = [&app, &flow, openItem] { app.push(std::make_unique<SearchScreen>(openItem, flow.statusFn())); };
        home.openSettings = openSettings;
        home.updateNotice = [&]() -> std::optional<std::string> {
            updateNotice.poll(device);
            const auto v = updateNotice.available(device);
            return v ? std::optional<std::string>(v->str()) : std::nullopt;
        };
        home.openUpdate = [&] {
            using Phase = Updater::Status::Phase;
            const Phase p = updater.status().phase;
            if (p == Phase::Available || p == Phase::NotInstallable || p == Phase::Downloaded) return pushUpdateScreen(app);
            // Found before a restart: check again from Settings, which opens the update screen.
            updater.reset();
            updater.check();
            openSettings();
        };
        home.safeModeNotice = [&safeNotice] { return safeNotice; };
        home.openPlugins = [&] {
            app.push(makeSettings());
            app.push(std::make_unique<PluginsScreen>([&]() -> PluginHost* { return pluginsRunning ? plugins.get() : nullptr; },
                                                     pluginsOffInfo));
        };
        home.dismissUpdate = [&] { updateNotice.dismiss(device); };
        home.openItem = openItem;
        home.status = flow.statusFn();
        home.body = [&pluginHome]() -> HomeBodyLink* { return pluginHome.get(); };
        home.accountChip = [&] { return accountsUi->chip(); };
        home.accountName = [&]() -> std::string {
            if (const AccountSession* s = switcher.session()) {
                for (const auto& a : accountsUi->accounts())
                    if (a.userId == s->userId() && !a.name.empty()) return a.name;
            }
            return {};
        };
        home.accountSheet = [&] { return accountsUi->sheet(); };
        home.accountChoice = [&](AccountSheet::Action a, int64_t userId) { accountsUi->sheetChoice(a, userId); };
        return std::make_unique<HomeScreen>(status, home, wallMs);
    };
    // A key Setup confirmed: the open account's new key, the key of the active account (dropped over
    // USB, or asked for), or the first account (Setup saved its config.json, which moves into the
    // account layout as an install from before accounts would). A key of another user isn't taken
    // here (adding an account is the account screens' job). True when the account is open and runs.
    // The tabs other than Home, made afresh for each account (a switch clears them all).
    auto setTabRoots = [&] {
        app.setRoot(1, std::make_unique<LibraryScreen>(openItem, flow.statusFn()));
        app.setRoot(2, std::make_unique<CollectionsScreen>(openItem, flow.statusFn()));
        app.setRoot(3, std::make_unique<NotesScreen>(
                           [&flow, &app](const ItemRow& r, std::optional<AnnotationRecord> at) {
                               if (r.fileState != AttachmentRecord::State::Local && !r.attachmentKey.empty() &&
                                   (r.files <= 1 || r.exactFile))  // not before "Open which file?"
                                   app.toast("Downloading the book…");  // Notes has no row to show progress in
                               flow.open(r, app, std::move(at));
                           }));
    };
    // The switcher's steps 1 and 5 for this app: what is bound to the account outside its session
    // goes as the account is left; the next one is bound, its screens made and its services
    // started (at startup: after the first screen, below; plugins load lazily, at the first event).
    bool appStarted = false;
    switcher.onLeave([&] {
        backgroundRound.abandon();  // a round of the account left ends unreported
        pluginEvents.rebind(plugins.get(), app);  // drop old account's confirms/runs and reset wokenAt_
        unbindSession();
    });
    switcher.onSetup([&] {  // the only account can't be opened: a key again, typed afresh (not the old one prefilled)
        setTabRoots();
        app.replaceRoot(0, makeSetup(Config{}, false, false));
    });
    switcher.onOpened([&](AccountSession& s) {
        config = s.config();
        activeAccount = s.userId();
        bindSession();
        setTabRoots();
        app.replaceRoot(0, makeHome());
        if (appStarted) startServices();
        accountsUi->opened(s);  // a removal waiting for this switch ends; an account just added syncs
    });
    // A key Setup confirmed: the open account's new key, the key of the active account (dropped over
    // USB, or asked for), or the first account (Setup saved its config.json, which moves into the
    // account layout as an install from before accounts would). A key of another user isn't taken
    // here (adding an account is the account screens' job). Home shows once the account is open.
    auto useKey = [&](const Config& c) {
        if (AccountSession* s = switcher.session()) {
            if (c.userId != s->userId()) {
                app.toast("This key is for another account");
                return;
            }
            if (!saveCredentials(paths, c)) {
                app.toast("Can't save the key on the Kindle");
                return;
            }
            forgetOldConfig(paths, c.userId);  // the key lives in its credentials only
            config = c;
            status.reset();
            flow.reset();
            s->restartSync(c);
            app.replaceRoot(0, makeHome());
            return;
        }
        if (*activeAccount == 0) {
            const auto first = openAccountLayout(paths, &why);
            if (!first || *first == 0) {
                log(LogLevel::Error, "account: the first account can't be set up (%s)", first ? "no userID" : why.c_str());
                app.toast("Can't set up the account on the Kindle");
                return;
            }
            activeAccount = first;
        }
        if (c.userId != *activeAccount) {
            app.toast("This key is for another account");
            return;
        }
        if (!saveCredentials(paths, c)) {
            app.toast("Can't save the key on the Kindle");
            return;
        }
        forgetOldConfig(paths, c.userId);
        config = c;
        switcher.switchTo(c.userId, AccountSwitcher::Why::Startup);  // Home, or why it can't be opened
    };
    AccountsUiDeps accountsDeps;
    accountsDeps.paths = paths;
    accountsDeps.resetFile = std::filesystem::path(paths.accountsRoot).parent_path().string() + "/reset-pin.txt";  // the USB zotero folder
    accountsDeps.wallMs = wallMs;
    accountsDeps.credentials = credentialsOf;
    accountsDeps.checkKey = [](Config& c, std::string* name) {
        CurlHttp http(kCaBundle);
        return checkAccount(http, c, name);
    };
    accountsDeps.enablePairServer = true;
    accountsDeps.keyOwner = [](const Config& c) {
        CurlHttp http(kCaBundle);
        return checkKeyOwner(http, c);
    };
    accountsDeps.keyChanged = [&](const Config& c) {
        config = c;
        status.reset();
        flow.reset();
        if (AccountSession* s = switcher.session()) s->restartSync(c);
    };
    accountsDeps.noAccount = [&](std::unique_ptr<Screen> setup) {  // the last account was removed
        activeAccount = 0;
        config.reset();
        setTabRoots();
        app.replaceRoot(0, std::move(setup));
    };
    accountsUi = std::make_unique<AccountsUi>(app, switcher, accountsDeps);
    makeSetup = [&](const Config& initial, bool imported, bool canGoBack) -> std::unique_ptr<Screen> {
        auto check = [](Config& c, std::string* name) {
            CurlHttp http(kCaBundle);
            return checkAccount(http, c, name);
        };
        auto connected = [&](const Config& c, Nav&) {
            app.defer([&, c] { useKey(c); });
        };
        auto setup = std::make_unique<SetupScreen>(initial, imported, paths.configDir, check, connected, canGoBack);
        // config.json only on a fresh install (no account list yet: the migration takes it in);
        // with a list, the key goes to the account's credentials only.
        SetupPurpose purpose;
        purpose.keepsConfigFile = firstSetupKeepsConfigFile(paths);
        purpose.enablePairServer = true;
        setup->setPurpose(std::move(purpose));
        return setup;
    };

    if (!startError.empty()) {
        // The move into the account layout failed: why, and nothing more (no account opened).
        setTabRoots();
        app.setRoot(0, std::make_unique<AccountErrorScreen>(startErrorTitle, startError));
    } else if (*activeAccount > 0 && config && !startup.imported) {
        switcher.switchTo(*activeAccount, AccountSwitcher::Why::Startup);  // its Home, or why it can't be opened
    } else if (*activeAccount == 0 && std::filesystem::exists(paths.accountsFile())) {
        // Every account was removed: a first one again, as Add account makes it (a config.json
        // dropped over USB fills it in; Setup checks it first).
        setTabRoots();
        app.setRoot(0, accountsUi->firstAccountSetup(config.value_or(Config{}), startup.imported));
    } else {
        // No account yet, or one just dropped over USB: confirm it on the Setup screen first.
        setTabRoots();
        app.setRoot(0, makeSetup(config.value_or(Config{}), startup.imported, false));
    }
    CurrentSync current(app);
    Lifecycle lifecycle(current, status, [&app, &device] { return loadSettings(app.library(), device).syncIntervalMinutes; },
                        [&switcher, usbDir = std::filesystem::path(paths.accountsRoot).parent_path().string()] {
                            const AccountSession* s = switcher.session();
                            return storageAvailable(s ? s->paths().filesDir : usbDir);  // the USB storage
                        },
                        storageUsesMtp() ? 0 : Lifecycle::kStorageCheckMs);
    lifecycle.attach(app);
    lifecycle.setLock([&] { accountsUi->lockNow(); }, [&lipc] { return deviceAsleep(*lipc); }, suspendedMs);  // Lock on sleep: the PIN pad is what the Kindle wakes to
    lifecycle.setOnBackground([&] {
        backgroundRound.onSleep();  // sleeping cuts background tasks short
        if (plugins) plugins->setBackground(true);  // and plugins' timers wait for the foreground
    });
    lifecycle.setOnForeground([&] {
        if (plugins) plugins->setBackground(false);
    });
    app.setReadingLandscape([&app, &device] { return loadSettings(app.library(), device).landscapeReading; });
    // The escape path: if the UI stops for 15 s, end the app (Zotero.sh then returns to the
    // Kindle home). Stays on through shutdown, which must not hang either.
    StallWatchdog watchdog(15'000, [](int64_t ms, const std::string& doing) {
        log(LogLevel::Error, "UI stuck for %lld ms (%s): exiting", static_cast<long long>(ms), doing.c_str());
        displayEmergencyExit();
        std::_Exit(3);
    });
    app.setHeartbeat([&watchdog](const char* doing) { watchdog.beat(doing); });
    app.start();
    appStarted = true;
    plugins->setBackground(app.inBackground());
    startServices();  // after the first screen: plugins load lazily, at the first event
    switch (const Confirmed c = updateConfirm.atFirstScreen(); c.note) {
        case StartupNote::Updated: app.toast("Updated to " + c.to.str()); break;
        case StartupNote::RolledBack:
            app.toast("The update to " + c.to.str() + " didn't start, so Zotero went back to " + c.from.str() + ".");
            break;
        case StartupNote::None: break;
    }
    // A config.json dropped over USB (startup.h): what became of it.
    auto accountName = [&paths](int64_t userId) {
        if (const auto st = readAccounts(paths.accountsFile()))
            for (const AccountEntry& e : st->accounts)
                if (e.userId == userId && !e.name.empty()) return e.name;
        return "account " + std::to_string(userId);
    };
    switch (startup.dropped) {
        case Startup::Dropped::KeyPending: accountsUi->checkDroppedKey(); break;  // kept once Zotero says it's theirs
        case Startup::Dropped::Added:
            if (activeAccount != startup.droppedUser) app.toast("Added " + accountName(startup.droppedUser));
            break;
        case Startup::Dropped::Refused:
            app.toast("config.json wasn't added: this Kindle has three accounts already");
            break;
        default: break;
    }
    if (std::getenv("ZK_DEBUG_STALL")) {  // proves the escape path on the device: freeze the UI on purpose
        const int64_t at = app.nowMs() + 5000;
        app.setWatchdog([at, &app] {
            if (app.nowMs() >= at) std::this_thread::sleep_for(std::chrono::seconds(60));
            return true;
        }, 1000);
    }
    for (int i = 1; i + 1 < argc; ++i)  // --open <attachmentKey>: open a book at start (device checks)
        if (!std::strcmp(argv[i], "--open") && switcher.session())
            if (auto att = app.library().attachment(argv[i + 1]))
                if (auto row = app.library().rowFor(att->parentKey.empty() ? att->key : att->parentKey, att->key)) flow.open(*row, app);
    const int rc = app.run();
    if (safeMode.counting) confirmSafeModeStart(paths.pluginsDir);  // a clean end is a good start, however short
    if (rc == 0) updateConfirm.cleanEnd();                          // for an update too
    watchdog.beat("shutting down");
    log(LogLevel::Info, "zotero exiting");
    // As a switch leaves an account (account_switch.h), without the push: every screen first...
    keyboard->hide();
    watchdog.beat("closing books");  // a reader may wait for its handwriting (ReaderScreen::kInkFlushMs)
    app.closeAll();                  // (readers go, so their render workers stop)
    // ...then the account: downloads cancelled, plugin host (interrupted: within 2 s), sync worker,
    // render workers, caches, library.
    watchdog.beat("closing the account");
    catalogService.cancel();
    catalogService.wait();
    switcher.close();
    if (plugins) plugins->stop();    // (never started with no account open)
    RenderWorker::waitForAll(3000);  // engines closed before static destructors run
    return rc;
}
