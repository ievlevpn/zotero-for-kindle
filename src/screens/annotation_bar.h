#pragma once
// The bar over a selection or a tapped highlight (spec §6.3 state 3): Zotero's 8 colours as
// gray dots with their names, the tag row (0.7: the four tags put on annotations most recently
// as chips, then + Tag), then Highlight · Underline · Note (new) or Comment · Delete (existing).
// Picking a colour only selects it; the buttons commit. On a new selection a chip only marks the
// tag for the highlight about to be made; on an existing annotation it adds or removes it at once.
//
// When some plugin has selection actions, the Create bar has a fourth button, More…: it turns
// the bar into a short list of those actions (title, the plugin's name dimmed beside it). While
// one runs, More… reads "Working…".
//
// Text (a web snapshot or a read-only group library, where nothing is highlighted): no colours,
// only Search, and More… when some plugin has selection actions.
//
// View (an annotation the Kindle may not change: another member's in a group, or any in a
// read-only group): one quiet line, "by Anna" (or why it can't be changed), and its comment under
// it if it has one; nothing to tap.

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <cairo.h>

#include "core/geometry.h"
#include "platform/input.h"
#include "screens/plugin_entries.h"
#include "store/records.h"
#include "ui/gesture.h"
#include "ui/text_field.h"

namespace zk {

struct ZoteroColour {
    const char* hex;
    const char* name;
};
const std::array<ZoteroColour, 8>& zoteroColours();
// The colour of a note row's mark (drawNoteRow): on a color screen (`color`) the annotation's
// Zotero colour; nullopt (gray) otherwise.
std::optional<uint32_t> noteMarkColour(const AnnotationRecord&, bool color);

class Library;
class Nav;

// The tag row (the annotation bar's, the sticky note pop-up's): a chip per recent tag (filled:
// the annotation has it), then + Tag. Chips are at least 9 mm tall; each is as wide as its tag,
// up to an equal share of the row (a long tag is cut with "…"), so the row fits any Kindle.
class TagRow {
public:
    static constexpr int kChips = 4;
    static constexpr int kH = 66;      // lightweight inline typographic tag strip (no bulky pills)
    static constexpr int kAdd = 1000;  // hit(): + Tag

    TagRow() = default;
    TagRow(std::vector<std::string> chips, std::vector<std::string> on);
    void place(Rect row);
    Rect rect() const { return rect_; }
    const std::vector<std::string>& chips() const { return chips_; }
    const std::vector<std::string>& on() const { return on_; }
    bool isOn(const std::string& tag) const;
    void setOn(std::vector<std::string> on);
    // The chips as now (after + Tag chose a tag, which leads them then).
    void setChips(std::vector<std::string> chips);
    Rect chipRect(int i) const { return chipRects_[static_cast<size_t>(i)]; }
    Rect addRect() const { return addRect_; }
    void draw(cairo_t*) const;
    int hit(Point) const;  // a chip's index, kAdd, or -1

private:
    std::vector<std::string> chips_, on_;
    Rect rect_, addRect_;
    std::vector<Rect> chipRects_;
};

// Another member's annotation in a group: their name (Zotero's createdByUser), for "by Anna" in
// lists and on the bar. "" for the user's own, anything in My Library, and an unnamed author.
std::string annotationAuthor(Library&, const AnnotationRecord&);
// "" when the Kindle may change the annotation (Library::annotationEditable); otherwise what the
// bar says instead: "by Anna", or "This group library is read-only".
std::string annotationReadOnly(Library&, const AnnotationRecord&);
constexpr const char* kReadOnlyGroup = "This group library is read-only";

// The chips' tags: the first TagRow::kChips of the tags put on annotations most recently here,
// optionally prioritizing the annotation's own attached tags first so active tags stay visible.
std::vector<std::string> recentChips(Library&, const std::vector<std::string>& attached = {});
// Adds `tag` to the annotation as it is now in the library (on), or takes it off; an added tag
// becomes the most recent. Saved as an edit to be sent (plugins told). Returns the annotation's
// tags afterwards; nullopt if it is gone (deleted, or a sync removed it).
std::optional<std::vector<std::string>> setAnnotationTag(Nav&, const std::string& key, const std::string& tag, bool on);
// + Tag: the tag picker over the screen (the library's tags, recent ones first, and "Add "xyz""
// for a new one); `reading`: opened from the reader or its panels (it turns with them).
void pickAnnotationTag(Nav&, std::function<void(const std::string& tag)> chosen, bool reading = true);
// Multi-toggle + Tag editor: pins `currentTags` at the top with checkmarks, loads recent + local
// annotation + synced Zotero /tags + item tags, and stays open until Done/Back.
void pickAnnotationTags(
    Nav&, std::vector<std::string> currentTags,
    std::function<std::optional<std::vector<std::string>>(const std::string& tag, bool on)> onToggle,
    bool reading = true);

class AnnotationBar {
public:
    enum class Mode { Create, Edit, Text, View };
    enum class Action { None, Colour, Highlight, Underline, Note, Comment, Convert, Delete, More, Plugin, Tag, AddTag, Search };
    struct Hit {
        Action action = Action::None;
        int colour = -1;  // Colour: the dot; Plugin: the action's index; Tag: the chip's
    };

    // `anchor`: the selection or highlight; the bar sits above it, or below if there's no room.
    // `more`: the More… button (Create and Text; some plugin has selection actions). `tags`: its tag
    // row (none in Text: nothing is highlighted there).
    AnnotationBar(Mode, Rect anchor, std::string colour, bool more = false, TagRow tags = {});

    Mode mode() const { return mode_; }
    Rect rect() const { return rect_; }
    Rect dotRect(int i) const;     // 0..7, Zotero's order (none in Text)
    Rect buttonRect(int i) const;  // Create: 0 Highlight, 1 Underline, 2 Note; Edit: 0 Comment, [1 To underline/highlight], last Delete; Text: 0 Search
    bool hasColours() const { return mode_ == Mode::Create || mode_ == Mode::Edit; }
    // Edit: optional middle button to convert highlight <-> underline ("" when not convertible).
    const std::string& convertLabel() const { return convertLabel_; }
    void setConvertLabel(std::string label) { convertLabel_ = std::move(label); }
    // Edit: optional inline comment shown at the top of the card (paginated when long).
    void setComment(std::string comment);
    const std::string& comment() const { return comment_; }
    int commentPages() const { return std::max(1, static_cast<int>(commentStarts_.size())); }
    int commentPage() const { return commentPage_; }
    bool turnCommentPage(int delta);
    Rect commentPreviewRect() const { return commentRect_; }
    int buttonCount() const { return buttons(); }
    // View: the line it shows ("by Anna"), and the comment under it ("" none).
    const std::string& label() const { return label_; }
    void setView(std::string label, std::string comment);
    const std::string& colour() const { return colour_; }
    void setColour(std::string c) { colour_ = std::move(c); }
    // More… tapped: the bar lists these instead (empty: back to the buttons).
    void showActions(std::vector<PluginAction>);
    bool listing() const { return !actions_.empty(); }
    const std::vector<PluginAction>& listed() const { return actions_; }  // what the list shows
    Rect actionRect(int i) const;  // a listed action's row
    void setWorking(bool w) { working_ = w; }
    bool working() const { return working_; }
    const TagRow& tags() const { return tags_; }
    TagRow& tags() { return tags_; }
    // A new selection's: a chip tapped marks or unmarks its tag (Create).
    void toggleTag(const std::string& tag);

    // `color`: the dots in Zotero's colours (a color screen), else in their gray shades.
    void draw(cairo_t*, bool color = false) const;
    Hit hit(Point) const;

    static constexpr int kH = 26 + 104 + 16 + TagRow::kH + 14 + 80 + 6;  // Editorial Card (no comment)
    static constexpr int kTextH = 96;  // Text: the editorial action row alone

private:
    int buttons() const {
        return mode_ == Mode::Create ? 3 + more_
             : mode_ == Mode::Text   ? 1 + more_
             : mode_ == Mode::View   ? 0
                                     : 2 + !convertLabel_.empty();
    }
    int height() const;
    static constexpr int kViewLabelH = 82;  // View with a comment: the label's row above it
    int cardWidth() const;
    void layoutComment();
    void place(int h);

    Mode mode_;
    Rect anchor_, rect_, commentRect_;
    std::string colour_, label_, comment_, convertLabel_;
    int commentH_ = 0;  // Edit/View: rendered comment text height
    std::vector<int> commentTops_, commentStarts_;
    int commentPage_ = 0;
    bool more_ = false, working_ = false;
    std::vector<PluginAction> actions_;
    TagRow tags_;
};

// Editing an existing annotation (spec §6.3 "tapping an existing highlight"): the Edit bar
// (a colour recolours at once), its comment in a field over the keyboard, and "Delete this
// highlight?" before deleting. Changes go to the library as edits to be sent; the caller
// refreshes the page's highlights when changed() and repaints the page when it closes.
class AnnotationEditor {
public:
    enum class Result { Open, Closed };
    // Optional in-memory store (used by Preview mode so edits/deletes never touch the library DB).
    struct Store {
        std::function<void(const AnnotationRecord&)> edit;
        std::function<void(const std::string& key)> remove;
    };

    // `chips`: the tag row's (recentChips()). `readOnly` (annotationReadOnly()): the annotation can't
    // be changed here; the bar only says so ("by Anna"), and the comment and Delete don't open.
    AnnotationEditor(AnnotationRecord, Rect anchor, std::vector<std::string> chips = {}, std::string readOnly = "",
                     Store store = {});
    ~AnnotationEditor();

    const std::string& key() const { return annotation_.key; }
    const AnnotationBar& bar() const { return bar_; }
    const AnnotationRecord& annotation() const { return annotation_; }
    bool readOnly() const { return bar_.mode() == AnnotationBar::Mode::View; }
    bool confirming() const { return state_ == State::Confirm; }
    bool commenting() const { return state_ == State::Comment; }
    bool wantsKeyboard() const { return commenting(); }
    // Straight to the comment, or to the confirmation (a sticky note's pop-up): there, Cancel closes.
    void editComment(Nav&);
    void confirmDelete(Nav&);
    // The confirmation's: "Delete this highlight?" (an area: "Delete this area?", a note: "Delete this note?")
    std::string question() const;
    Rect rect() const;              // what is drawn now: the bar, the question or the comment box
    Rect confirmRect(int i) const;  // 0 Delete, 1 Cancel
    static Rect commentRect();                // above the device's keyboard (when lipc says nothing)
    static Rect commentRectAbove(Rect keyboard);  // above this keyboard; commentRect() if it is empty
    static Rect commentCancelRect(Rect box);
    static Rect commentSaveRect(Rect box);

    // True once since the last call if the annotation changed (the page's highlights need redoing).
    bool takeChanged();

    void draw(cairo_t*, bool color = false) const;  // `color`: as AnnotationBar::draw
    Result onTap(Point, Nav&);
    Result onGesture(const Gesture&, Nav&);  // full gesture handling in Comment mode (tap cursor, double-tap word, drag select)
    bool onSwipe(Direction, Nav&);  // flips inline comment pages when paginated; returns true if handled
    Result onKey(const KeyEvent&, Nav&);
    const TextField& commentField() const { return commentField_; }

private:
    enum class State { Bar, Confirm, Comment };
    void enter(State, Nav&);
    Result saveComment(Nav&);  // the comment box closes: what was typed is saved (nothing if unchanged)

    AnnotationRecord annotation_;
    AnnotationBar bar_;
    State state_ = State::Bar;
    TextField commentField_;
    std::string base_;  // the comment as the box opened with it: unchanged, nothing is saved
    Rect commentBox_;  // placed when the comment opens, above the keyboard as it is then
    bool changed_ = false;
    bool direct_ = false;  // opened at the comment or the confirmation: no bar to go back to
    Store store_;
    std::shared_ptr<AnnotationEditor*> self_;  // + Tag's picker: this editor, or null once it is gone
};

}  // namespace zk
