#include "screens/open_flow.h"

#include "screens/book.h"
#include "screens/file_choice.h"
#include "screens/reader.h"

namespace zk {

std::string OpenFlow::statusFor(const std::string& key) const {
    auto it = pending_.find(key);
    if (it != pending_.end()) return it->second.status;
    for (const auto& [k, p] : pending_)
        if (!key.empty() && p.listKey == key) return p.status;
    return {};
}

void OpenFlow::openNow(const ItemRow& row, Nav& nav, const std::optional<AnnotationRecord>& at) {
    nav.library().markOpened(row.key, row.attachmentKey, wallMs_());
    if (readerFactory_)
        if (auto reader = readerFactory_(row, nav)) {
            if (at)
                if (auto* r = dynamic_cast<ReaderScreen*>(reader.get())) r->jumpToAnnotation(*at);
            nav.push(std::move(reader));
            return;
        }
    nav.push(std::make_unique<BookScreen>(row));
}

namespace {
void tell(std::vector<OpenFlow::Done>& done, const std::string& error) {
    auto waiting = std::move(done);
    done.clear();
    for (auto& d : waiting)
        if (d) d(error);
}
}  // namespace

void OpenFlow::reset() {
    auto old = std::move(pending_);
    pending_.clear();
    for (auto& [k, p] : old) tell(p.done, "Cancelled");
}

void OpenFlow::open(const ItemRow& row, Nav& nav, std::optional<AnnotationRecord> at, Done done) {
    if (row.files > 1 && !row.exactFile) {
        auto files = nav.library().fileChoices(row.key);
        if (files.size() > 1) {
            const std::string listKey = row.attachmentKey;
            nav.push(std::make_unique<FileChoiceScreen>(
                row, std::move(files), const_cast<Screen*>(nav.top()),
                [this, at, listKey, done](const ItemRow& r, Nav& n) { start(r, n, at, listKey, done); },
                [done] {
                    if (done) done("Cancelled");
                }));
            return;
        }
    }
    start(row, nav, std::move(at), row.attachmentKey, std::move(done));
}

void OpenFlow::start(const ItemRow& row, Nav& nav, std::optional<AnnotationRecord> at, const std::string& listKey,
                     Done done) {
    if (row.attachmentKey.empty()) {
        bool linked = false;
        for (const auto& a : nav.library().attachmentsOf(row.key))
            linked |= a.linkMode == "linked_file" &&
                      isReadableType(a.contentType);
        const std::string why = linked ? "This file is only on your computer." : "No EPUB, PDF or saved web page for this item.";
        nav.toast(why);
        if (done) done(why);
        return;
    }
    auto it = pending_.find(row.attachmentKey);
    if (it != pending_.end() && it->second.running) {  // already downloading: it joins that one
        if (done) it->second.done.push_back(std::move(done));
        return;
    }
    if (row.fileState == AttachmentRecord::State::Local) {
        pending_.erase(row.attachmentKey);
        for (auto it2 = pending_.begin(); it2 != pending_.end();) {
            if (!it2->second.running && (it2->second.listKey == listKey || it2->second.row.key == row.key))
                it2 = pending_.erase(it2);
            else ++it2;
        }
        openNow(row, nav, at);
        if (done) done("");
        nav.sync().openBook(row.key, row.attachmentKey);  // refreshes its highlights
        return;
    }
    if (it != pending_.end()) tell(it->second.done, "Cancelled");  // a retry replaces the failed one
    for (auto it2 = pending_.begin(); it2 != pending_.end();) {
        if (!it2->second.running && it2->first != row.attachmentKey &&
            (it2->second.listKey == listKey || it2->second.row.key == row.key))
            it2 = pending_.erase(it2);
        else ++it2;
    }
    const bool waitingForSync = nav.sync().busy();
    Pending p{row, nav.top() ? nav.top()->serial() : 0, waitingForSync ? "Waiting for sync to finish…" : "Downloading…", true, std::move(at), listKey, {}};
    if (done) p.done.push_back(std::move(done));
    pending_[row.attachmentKey] = std::move(p);
    nav.sync().openBook(row.key, row.attachmentKey);
    if (waitingForSync) nav.redrawAll(Waveform::Ui);  // show "Waiting for sync to finish…" immediately
}

void OpenFlow::onSyncEvent(const SyncEvent& e, Nav& nav) {
    auto it = pending_.find(e.attachmentKey);
    if (it == pending_.end()) return;
    Pending& p = it->second;
    if (e.kind == SyncEvent::Kind::DownloadProgress) {
        if (e.error) p.status = e.error->message;  // waiting, and why (Zotero asked to)
        else p.status = e.total > 0 ? "Downloading " + std::to_string(100 * e.done / e.total) + "%" : "Downloading…";
    } else if (e.kind == SyncEvent::Kind::DownloadFinished) {
        // The failed one came down since without a tap (a kept collection's): no surprise book.
        // If that failed too, its error replaces the progress the row showed meanwhile.
        if (!p.running && !e.error) {
            pending_.erase(it);
            return;
        }
        if (e.error) p.status = e.error->message + (e.error->details.empty() ? "" : " (" + e.error->details + ")");
        if (!p.running) return;
        p.running = false;
        if (e.error) {
            // Surface download errors via toast if we're on a screen that doesn't render row status (e.g. ItemDetails, Notes).
            const bool stillThere = p.from && nav.top() && nav.top()->serial() == p.from;
            if (stillThere && p.done.empty()) nav.toast(e.error->message);
            tell(p.done, e.error->message);
            return;
        }
        const ItemRow row = p.row;
        const auto at = p.at;
        const bool stillThere = p.from && nav.top() && nav.top()->serial() == p.from;
        auto done = std::move(p.done);
        pending_.erase(it);
        if (stillThere) {
            ItemRow fresh = nav.library().rowFor(row.key, row.attachmentKey).value_or(row);
            openNow(fresh, nav, at);
            tell(done, "");
        } else {
            tell(done, "Cancelled");
        }
    }
}

}  // namespace zk
