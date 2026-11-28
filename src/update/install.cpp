#include "update/install.h"

#include "core/log.h"

#include <fcntl.h>
#include <miniz.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>

namespace zk {

namespace fs = std::filesystem;

namespace {

const char* const kSwapped[] = {"bin", "lib", "share"};
const char* const kDownloadFiles[] = {"zotero-for-kindle.zip", "zotero-for-kindle.zip.part"};

std::optional<nlohmann::json> readJson(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (j.is_discarded()) return std::nullopt;
    return j;
}

int64_t userIdIn(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("userId")) return 0;
    const auto& v = j["userId"];
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_string()) return std::strtoll(v.get<std::string>().c_str(), nullptr, 10);
    return 0;
}

// config.json is worth a backup only as an account's key: before the account layout (no
// accounts.json), or naming an account the list has. A removed account's key is never kept.
bool configOfListedAccount(const InstallPaths& p) {
    std::error_code ec;
    if (p.accountsFile.empty() || !fs::exists(p.accountsFile, ec)) return true;
    const auto config = readJson(p.configFile);
    const auto list = readJson(p.accountsFile);
    const int64_t user = config ? userIdIn(*config) : 0;
    if (user <= 0 || !list || !list->is_object() || !list->contains("accounts") || !(*list)["accounts"].is_array()) return false;
    for (const auto& a : (*list)["accounts"])
        if (userIdIn(a) == user) return true;
    return false;
}

// installRelease and a deferred confirmation (UpdateConfirm, on the UI thread) both change update/:
// never at once. The UI thread only tries it: an install under way confirms the running version itself.
std::mutex gInstallMutex;
const char* const kRequiredFiles[] = {"bin/zotero", "bin/zk-sync", "lib/libzk-epub.so", "lib/libzk-pdf.so",
                                      "share/cacert.pem", "Zotero.sh"};

UserError incomplete(const std::string& details) {
    return {ErrorKind::Checksum, "The update is incomplete, so nothing was installed.", details};
}

bool safeName(const std::string& name) {
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos) return false;
    for (const auto& part : fs::path(name))
        if (part == "..") return false;
    return true;
}

// What's missing from an unpacked release ("" = complete).
std::string missingFrom(const fs::path& dir) {
    std::error_code ec;
    for (const char* f : kRequiredFiles)
        if (!fs::is_regular_file(dir / f, ec) || fs::file_size(dir / f, ec) == 0) return f;
    const fs::path hyph = dir / "share/crengine/hyph";
    if (!fs::is_directory(hyph, ec) || fs::is_empty(hyph, ec)) return "share/crengine/hyph";
    return "";
}

bool writeDurably(const fs::path& path, const std::string& text) {
    const fs::path tmp = path.string() + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && ::fsync(fd) == 0;
    ::close(fd);
    std::error_code ec;
    if (ok) fs::rename(tmp, path, ec);
    if (const int dir = ::open(path.parent_path().c_str(), O_RDONLY); dir >= 0) {  // the rename, too
        ::fsync(dir);
        ::close(dir);
    }
    return ok && !ec;
}

std::string readLine(const fs::path& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}

// A consistent copy of a live database (WAL included) through SQLite's backup API.
bool backupDatabase(const std::string& from, const std::string& to, const std::function<void(const char*)>& beat,
                    std::string* error) {
    sqlite3 *src = nullptr, *dst = nullptr;
    bool ok = sqlite3_open_v2(from.c_str(), &src, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
              sqlite3_open(to.c_str(), &dst) == SQLITE_OK;
    if (ok) {
        sqlite3_backup* b = sqlite3_backup_init(dst, "main", src, "main");
        ok = b != nullptr;
        int rc = SQLITE_OK;
        while (ok && (rc = sqlite3_backup_step(b, 256)) != SQLITE_DONE) {
            if (rc != SQLITE_OK && rc != SQLITE_BUSY && rc != SQLITE_LOCKED) ok = false;
            if (beat) beat("update: backing up the library");
            if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) sqlite3_sleep(50);
        }
        if (b && sqlite3_backup_finish(b) != SQLITE_OK) ok = false;
    }
    if (!ok && error) *error = std::string("database backup: ") + sqlite3_errmsg(dst ? dst : src);
    sqlite3_close(src);
    sqlite3_close(dst);
    return ok;
}

int64_t librarySize(const std::string& dbPath) {
    int64_t n = 0;
    std::error_code ec;
    for (const char* f : {"", "-wal"})
        if (const auto size = fs::file_size(dbPath + f, ec); !ec) n += static_cast<int64_t>(size);
    return n;
}

// Every account's library that is there (the open one first), or — short of space for them all
// beside the backup — the open one only.
std::vector<AccountLibrary> librariesToBackUp(const InstallPaths& p, const fs::path& old, const InstallHooks& hooks) {
    std::vector<AccountLibrary> all;
    std::error_code ec;
    if (p.libraries)
        for (AccountLibrary& a : p.libraries())
            if (a.userId > 0 && fs::exists(a.dbPath, ec)) all.push_back(std::move(a));
    if (all.size() < 2) return all;
    int64_t needed = 0;
    for (const AccountLibrary& a : all) needed += librarySize(a.dbPath);
    int64_t free = INT64_MAX;
    if (hooks.freeSpace) free = hooks.freeSpace(old.string());
    else if (const auto space = fs::space(old, ec); !ec) free = static_cast<int64_t>(space.available);
    if (needed <= free) return all;
    log(LogLevel::Warn, "update: %lld bytes free, every library needs %lld: only the open account's (%lld) is backed up",
        static_cast<long long>(free), static_cast<long long>(needed), static_cast<long long>(all.front().userId));
    all.resize(1);
    return all;
}

bool parseState(const std::string& line, std::string* word, Version* from, Version* to) {
    std::istringstream in(line);
    std::string f, t;
    if (!(in >> *word >> f >> t)) return false;
    auto vf = parseVersion(f), vt = parseVersion(t);
    if (!vf || !vt) return false;
    *from = *vf;
    *to = *vt;
    return true;
}

}  // namespace

bool unpackRelease(const std::string& zipPath, const std::string& newDir, UserError* err) {
    const fs::path out(newDir);
    std::error_code ec;
    fs::remove_all(out, ec);
    auto fail = [&](UserError e) {
        std::error_code ignored;
        fs::remove_all(out, ignored);
        log(LogLevel::Warn, "update: unpack failed: %s", e.details.c_str());
        if (err) *err = std::move(e);
        return false;
    };
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zipPath.c_str(), 0)) return fail(incomplete("not a zip"));
    bool ok = true;
    std::string details;
    const mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n && ok; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) {
            ok = false;
            details = "unreadable entry";
            break;
        }
        const std::string name = st.m_filename;
        if (!safeName(name)) {
            ok = false;
            details = "unsafe entry " + name;
            break;
        }
        if (st.m_is_directory) continue;
        fs::path dest;
        if (name.rfind("zotero/", 0) == 0) dest = out / name.substr(7);
        else if (name == "documents/Zotero.sh") dest = out / "Zotero.sh";
        else continue;
        fs::create_directories(dest.parent_path(), ec);
        if (ec || !mz_zip_reader_extract_to_file(&zip, i, dest.c_str(), 0)) {
            ok = false;
            details = "can't extract " + name;
        }
    }
    mz_zip_reader_end(&zip);
    if (!ok) return fail(incomplete(details));
    const std::string missing = missingFrom(out);
    if (!missing.empty()) return fail(incomplete("missing " + missing));
    const auto exec = fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read |
                      fs::perms::others_exec;
    for (const auto& f : fs::directory_iterator(out / "bin", ec)) fs::permissions(f.path(), exec, ec);
    fs::permissions(out / "Zotero.sh", exec, ec);
    return true;
}

// An update to `running` that the launcher marked installed/tried counts as good: its state and
// backups go (the state first, on disk before the backup starts going: see startupState). Not the
// downloads: a newer update may be on its way in update/new and the zip. False: no such state.
bool confirmRunning(const InstallPaths& p, Version running) {
    const fs::path update(p.updateDir());
    std::string word;
    Version from, to;
    if (!parseState(readLine(update / "state"), &word, &from, &to) || (word != "installed" && word != "tried") ||
        to != running)
        return false;
    std::error_code ec;
    fs::remove(update / "state", ec);
    ::sync();
    for (const char* leftover : {"state.tmp", "old", "trash"}) fs::remove_all(update / leftover, ec);
    if (!p.configFile.empty()) fs::remove(p.configFile + ".old", ec);
    if (!p.accountsFile.empty()) fs::remove(p.accountsFile + ".old", ec);
    log(LogLevel::Info, "update: %s confirmed", to.str().c_str());
    return true;
}

bool installRelease(const InstallPaths& p, const std::string& newDir, Version from, Version to,
                    std::function<void(const char*)> beat, UserError* err, InstallHooks hooks) {
    std::lock_guard<std::mutex> installing(gInstallMutex);
    const fs::path app(p.appDir), update(p.updateDir()), old = update / "old", trash = update / "trash";
    const fs::path fresh(newDir);
    auto step = [&](const char* what) {
        if (beat) beat(what);
    };
    if (!hooks.flush) hooks.flush = [] { ::sync(); };
    std::error_code ec;
    // The unpacked release and its zip are of no use after a failure: the next try downloads again.
    auto dropDownload = [&] {
        if (p.appDir.empty()) return;  // the desktop: nothing was downloaded
        std::error_code ignored;
        fs::remove_all(fresh, ignored);
        for (const char* zip : kDownloadFiles) fs::remove(update / zip, ignored);
    };
    // The running version, an update not yet confirmed (its first minute): it runs well enough to
    // install the next one, so it is confirmed now and the new backup is of it.
    if (fs::exists(update / "state", ec) && confirmRunning(p, from))
        log(LogLevel::Info, "update: confirmed before installing %s", to.str().c_str());
    if (fs::exists(update / "state", ec)) {  // an earlier update the launcher hasn't settled: its backup stays
        log(LogLevel::Warn, "update: %s not installed: an earlier update is pending", to.str().c_str());
        if (err) *err = {ErrorKind::Other, "Restart Zotero before updating.", "update/state exists"};
        dropDownload();
        return false;
    }
    const std::string configBackup = p.configFile + ".old";
    const std::string accountsBackup = p.accountsFile + ".old";
    auto failBeforeSwap = [&](const std::string& details) {
        std::error_code ignored;
        fs::remove_all(old, ignored);
        if (!p.configFile.empty()) fs::remove(configBackup, ignored);
        if (!p.accountsFile.empty()) fs::remove(accountsBackup, ignored);
        dropDownload();
        log(LogLevel::Warn, "update: install of %s failed before the swap: %s", to.str().c_str(), details.c_str());
        if (err) *err = {ErrorKind::Other, "Couldn't install the update. Nothing was changed.", details};
        return false;
    };
    if (p.appDir.empty()) return failBeforeSwap("no app folder");
    if (const std::string missing = missingFrom(fresh); !missing.empty()) return failBeforeSwap("missing " + missing);

    // 1. Copies of everything a rollback restores; the running install stays as it is.
    fs::remove_all(old, ec);
    fs::create_directories(old, ec);
    if (ec) return failBeforeSwap("can't create " + old.string() + ": " + ec.message());
    for (const char* d : kSwapped) {
        step("update: backing up the app");
        if (fs::exists(app / d, ec) && !ec) fs::copy(app / d, old / d, fs::copy_options::recursive, ec);
        if (ec) return failBeforeSwap(std::string("backup of ") + d + ": " + ec.message());
    }
    if (fs::exists(p.launcherPath, ec) && !ec) fs::copy_file(p.launcherPath, old / "Zotero.sh", ec);
    if (ec) return failBeforeSwap("backup of the launcher: " + ec.message());
    // The account list's backup and an old config.json's stay beside them, off the USB drive, private.
    // A config.json naming no listed account (a removed one's) is nobody's key: not kept anywhere.
    for (const auto& [file, backup] : {std::pair{p.configFile, configBackup}, std::pair{p.accountsFile, accountsBackup}}) {
        if (file.empty() || !fs::exists(file, ec) || ec) continue;
        if (file == p.configFile && !configOfListedAccount(p)) {
            log(LogLevel::Warn, "update: %s names no account on the Kindle; not backed up", file.c_str());
            continue;
        }
        fs::copy_file(file, backup, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::permissions(backup, fs::perms::owner_read | fs::perms::owner_write, ec);
        if (ec) return failBeforeSwap("backup of " + file + ": " + ec.message());
    }
    std::string dbError;
    if (!p.dbPath.empty() && fs::exists(p.dbPath, ec) && !ec && !backupDatabase(p.dbPath, (old / "zotero.db").string(), beat, &dbError))
        return failBeforeSwap(dbError);
    for (const AccountLibrary& a : librariesToBackUp(p, old, hooks)) {
        fs::create_directories(old / "accounts" / std::to_string(a.userId), ec);
        if (ec || !backupDatabase(a.dbPath, (old / "accounts" / std::to_string(a.userId) / "zotero.db").string(), beat, &dbError))
            return failBeforeSwap(ec ? "can't create the backup of account " + std::to_string(a.userId) + ": " + ec.message()
                                     : dbError);
    }

    // 2. From here on an interrupted install is undone by the launcher: the backup must be on disk first.
    hooks.flush();
    if (!writeDurably(update / "state", "installing " + from.str() + " " + to.str() + "\n"))
        return failBeforeSwap("can't write the state");

    // 3. The swap.
    step("update: swapping in the new version");
    auto failDuringSwap = [&](const std::string& details) {
        log(LogLevel::Error, "update: install of %s failed during the swap: %s", to.str().c_str(), details.c_str());
        if (err)
            *err = {ErrorKind::Other, "The update didn't finish. Zotero will go back to " + from.str() + ".", details};
        return false;
    };
    fs::remove_all(trash, ec);
    fs::create_directories(trash, ec);
    for (const char* d : kSwapped) {
        if (fs::exists(app / d, ec) && !ec) fs::rename(app / d, trash / d, ec);
        if (!ec) fs::rename(fresh / d, app / d, ec);
        if (ec) return failDuringSwap(std::string("swap of ") + d + ": " + ec.message());
    }
    const fs::path launcherTmp = p.launcherPath + ".new";
    fs::copy_file(fresh / "Zotero.sh", launcherTmp, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::permissions(launcherTmp, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read, ec);
    if (!ec) fs::rename(launcherTmp, p.launcherPath, ec);
    if (ec) return failDuringSwap("launcher: " + ec.message());
    // The second library app that releases up to 0.6.0 put beside it, Zotero (no plugins), is gone:
    // safe mode is automatic and the OFF file. Best effort, only these two paths; never fails the install.
    const fs::path docs = fs::path(p.launcherPath).parent_path();
    for (const char* stale : {"Zotero-no-plugins.sh", "Zotero-no-plugins.sh.sdr"}) {
        std::error_code e2;
        if (!fs::exists(docs / stale, e2)) continue;
        fs::remove_all(docs / stale, e2);
        if (e2) log(LogLevel::Warn, "update: %s not removed: %s", stale, e2.message().c_str());
        else log(LogLevel::Info, "update: removed %s", stale);
    }
    if (fs::exists(fresh / "LICENSE", ec) && !ec) fs::copy_file(fresh / "LICENSE", app / "LICENSE", fs::copy_options::overwrite_existing, ec);
    fs::remove_all(fresh, ec);

    // 4. Done: the launcher starts the new version next.
    hooks.flush();
    if (!writeDurably(update / "state", "installed " + from.str() + " " + to.str() + "\n"))
        return failDuringSwap("can't write the state");
    log(LogLevel::Info, "update: %s installed over %s; restarting", to.str().c_str(), from.str().c_str());
    return true;
}

namespace {

// commit: the start is confirmed, the backups go. Not committed (the first screen): only what to
// say, nothing deleted but the launcher's note of a rollback (shown once).
Confirmed startupState(const InstallPaths& p, Version running, bool commit) {
    Confirmed c;
    if (p.appDir.empty()) return c;
    const fs::path update(p.updateDir());
    std::error_code ec;
    std::string word;
    if (fs::exists(update / "rolled-back", ec)) {
        std::string from, to;
        std::istringstream in(readLine(update / "rolled-back"));
        in >> from >> to;
        fs::remove(update / "rolled-back", ec);
        for (const char* leftover : {"new", "zotero-for-kindle.zip", "zotero-for-kindle.zip.part"})  // the failed release
            fs::remove_all(update / leftover, ec);
        if (auto f = parseVersion(from), t = parseVersion(to); f && t) {
            c = {StartupNote::RolledBack, *f, *t};
            log(LogLevel::Warn, "update: %s didn't start; back on %s", t->str().c_str(), f->str().c_str());
        }
        return c;
    }
    // Everything an update leaves in update/ and beside the account. The state goes first: without it
    // the launcher never rolls back, so a clean-up cut short is finished at a later start.
    // FAT orders nothing by itself: the state's removal reaches the disk before old/ starts going, or a
    // power cut could leave a "tried" state over a half-deleted backup for the launcher to restore.
    auto clearAll = [&] {
        fs::remove(update / "state", ec);
        ::sync();
        for (const char* leftover : {"state.tmp", "old", "new", "trash", "zotero-for-kindle.zip", "zotero-for-kindle.zip.part"})
            fs::remove_all(update / leftover, ec);
        if (!p.configFile.empty()) fs::remove(p.configFile + ".old", ec);
        if (!p.accountsFile.empty()) fs::remove(p.accountsFile + ".old", ec);
    };
    Version from, to;
    if (!fs::exists(update / "state", ec)) {  // a download never installed, or a clean-up cut short
        if (commit) clearAll();
        return c;
    }
    if (!commit) {
        if (parseState(readLine(update / "state"), &word, &from, &to) && (word == "installed" || word == "tried") &&
            to == running)
            c = {StartupNote::Updated, from, to};
        return c;
    }
    // Here the running version has confirmed its start. A state the
    // launcher acts on that names the running version (as either end) stays: from = a rollback the
    // launcher hasn't finished (it tries again at the next start), to = the confirmation below.
    const std::string line = readLine(update / "state");
    std::istringstream(line) >> word;
    if (word != "installing" && word != "installed" && word != "tried") {
        // Unreadable (a torn write): the launcher rolls it back only if there is an old/bin to go back to.
        if (fs::exists(update / "old/bin", ec)) return c;
        log(LogLevel::Warn, "update: unreadable state \"%s\" with nothing to roll back: cleared", line.c_str());
        clearAll();
        return c;
    }
    if (!parseState(line, &word, &from, &to)) return c;  // the launcher's to settle
    if (running != from && running != to) {
        // Another version was put in place (over USB, say) and has started: going back to `from`
        // would undo it, and the backup guards an update that is no longer here.
        log(LogLevel::Warn, "update: stale state \"%s\" while %s runs: cleared with its backup", line.c_str(),
            running.str().c_str());
        clearAll();
        return c;
    }
    if ((word != "installed" && word != "tried") || to != running) return c;
    clearAll();
    log(LogLevel::Info, "update: %s confirmed", to.str().c_str());
    return {StartupNote::Updated, from, to};
}

}  // namespace

Confirmed confirmStartup(const InstallPaths& p, Version running) { return startupState(p, running, true); }

Confirmed confirmStartup(const InstallPaths& p) { return confirmStartup(p, appVersion()); }

UpdateConfirm::UpdateConfirm(InstallPaths p, Version running) : paths_(std::move(p)), running_(running) {}
Confirmed UpdateConfirm::atFirstScreen() {
    const Confirmed c = startupState(paths_, running_, false);
    if (c.note == StartupNote::Updated) {
        // What the install left of its download; nothing downloads yet this early.
        std::error_code ec;
        for (const char* leftover : {"new", "zotero-for-kindle.zip", "zotero-for-kindle.zip.part"})
            fs::remove_all(fs::path(paths_.updateDir()) / leftover, ec);
        return c;  // pending: confirmed later
    }
    // Nothing of ours to confirm: tidy up now, as before the deferral. Waiting would delete what
    // an update started in the next minute downloads and backs up.
    if (c.note == StartupNote::None) startupState(paths_, running_, true);
    pending_ = false;
    return c;
}

void UpdateConfirm::tick(int64_t nowMs, bool foreground) {
    if (!pending_) return;
    if (foreground && frontSince_ < 0) frontSince_ = nowMs;
    if (!foreground && frontSince_ >= 0) {
        frontMs_ += nowMs - frontSince_;
        frontSince_ = -1;
    }
    if (frontMs_ + (frontSince_ >= 0 ? nowMs - frontSince_ : 0) >= kConfirmMs) due_ = true;
    // The deletion and the disk sync wait for the background (the screensaver, a system dialog):
    // never in the middle of a page turn.
    if (due_ && !foreground) confirm();
}

std::optional<int64_t> UpdateConfirm::wakeAt(int64_t) const {
    if (!pending_ || due_ || frontSince_ < 0) return std::nullopt;
    return frontSince_ + kConfirmMs - frontMs_;
}

void UpdateConfirm::cleanEnd() {
    if (pending_) confirm();
}

void UpdateConfirm::confirm() {
    std::unique_lock<std::mutex> lock(gInstallMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;  // an install is under way: it confirms this version itself
    pending_ = false;
    confirmRunning(paths_, running_);
}

}  // namespace zk
