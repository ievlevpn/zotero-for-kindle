#pragma once
// About this item (More… on the item sheet): every author and editor, type, date, publication,
// collections, tags, each file with its own Remove from Kindle (and Open, when there are two or
// more EPUBs and PDFs), the plugins' item actions (a Plugins section: title and plugin name;
// "Working…" while one runs, then its result pop-up), and the abstract. It takes as many pages as
// the files and plugin rows need; the abstract fills the rest of the last page (cut there).

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "screens/plugin_entries.h"
#include "screens/plugin_result.h"
#include "screens/screen.h"
#include "store/library.h"

namespace zk {

class ItemDetailsScreen final : public Screen {
public:
    // `open` opens the item (as a tap on its row does); may be null.
    ItemDetailsScreen(ItemRow, std::function<void(const ItemRow&)> open, StatusFn status = {});
    void draw(Canvas&) override;
    void onGesture(const Gesture&, Nav&) override;
    void onSyncEvent(const SyncEvent&, Nav&) override;
    void onShow(Nav&) override;
    void onTick(Nav&) override;
    void onClose(Nav&) override;
    bool showsTabBar() const override { return false; }

    static Rect openRect();
    std::vector<Rect> collectionRects() const;  // one per collection row on the current page (tap to jump)
    std::vector<Rect> removeRects() const;  // one per file on the Kindle, in files order (else empty)
    std::vector<Rect> trashRects() const;   // one per deletable attachment in Zotero, in files order
    std::vector<Rect> fileOpenRects() const;  // one per readable file if more than one (and `open`), in files order
    const ItemDetails& details() const { return details_; }
    const std::vector<PluginAction>& actions() const { return actions_; }
    std::vector<Rect> actionRects() const;  // the Plugins section's rows, by action (laid out by draw; empty: another page)
    const PluginResult* result() const { return result_.get(); }
    // A crowded item takes more than one page (swipe up and down), its "2 / 3" right of Open.
    int page() const { return page_; }
    int pages() const { return pages_; }  // as last drawn
    static Rect pageIndicatorRect();

private:
    ItemRow row_;
    std::function<void(const ItemRow&)> open_;
    StatusFn status_;
    ItemDetails details_;
    std::string library_;  // a group item's library ("Library" section)
    bool editableLib_ = true;  // whether attachments in this library can be moved to Zotero Trash
    std::string confirming_;       // attachment key whose Remove from Kindle was tapped once
    std::string confirmingTrash_;  // attachment key whose Delete in Zotero was tapped once
    mutable std::vector<std::pair<ItemDetails::CollectionRef, Rect>> collectionTargets_;  // laid out by draw
    mutable std::vector<std::pair<std::string, Rect>> removeTargets_, trashTargets_, openTargets_;  // laid out by draw
    std::vector<PluginAction> actions_;
    mutable std::vector<Rect> actionRects_;  // laid out by draw
    std::unique_ptr<PluginResult> result_;
    int running_ = -1;  // the action whose run result_ is
    uint64_t entriesVersion_ = 0;
    int page_ = 0;
    int pages_ = 1;
};

}  // namespace zk
