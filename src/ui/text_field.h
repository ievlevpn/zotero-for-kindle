#pragma once
// The text of an input field, edited by key events (Kindle system keyboard or desktop keys),
// with UTF-8 cursor positioning and text selection (tap, double-tap word select, drag select).

#include <algorithm>
#include <cstdint>
#include <string>

#include "core/geometry.h"
#include "platform/input.h"

namespace zk {

class TextField {
public:
    // Text inserts at cursor (replacing any selection); Backspace deletes selection or
    // max(1, deleteBefore) code points before cursor; Replace deletes selection (or deleteBefore
    // code points) then inserts text; Return submits.
    void apply(const KeyEvent&);
    const std::string& text() const { return text_; }
    void setText(std::string t);
    void clear() { setText({}); }
    bool submitted() const { return submitted_; }

    size_t cursor() const { return cursor_; }
    size_t anchor() const { return anchor_; }
    bool hasSelection() const { return cursor_ != anchor_; }
    size_t selStart() const { return std::min(cursor_, anchor_); }
    size_t selEnd() const { return std::max(cursor_, anchor_); }
    std::string selectedText() const { return text_.substr(selStart(), selEnd() - selStart()); }

    void setCursor(size_t bytePos);
    void setSelection(size_t anchorByte, size_t cursorByte);
    void clearSelection() { anchor_ = cursor_; }
    void selectWordAt(size_t bytePos);

    // Tap at `bytePos` / screen `pos` at time `nowMs`: single tap moves cursor, quick second tap
    // selects the word at `bytePos` (returns true when a word was selected).
    bool handleTap(size_t bytePos, Point pos, int64_t nowMs);
    void beginDrag(size_t startByte, size_t currentByte);
    void updateDrag(size_t currentByte);

    // Persistent viewport scroll state (kept up to date by editable text drawing / hit-testing).
    int scrollX() const { return scrollX_; }
    void setScrollX(int x) const { scrollX_ = std::max(0, x); }
    int firstLine() const { return firstLine_; }
    void setFirstLine(int line) const { firstLine_ = std::max(0, line); }

private:
    size_t snapBoundary(size_t bytePos) const;
    size_t prevUtf8(size_t bytePos) const;
    size_t nextUtf8(size_t bytePos) const;
    bool deleteSelection();
    void deleteBeforeCursor(int count);
    void insertAtCursor(const std::string& s);

    std::string text_;
    size_t cursor_ = 0;
    size_t anchor_ = 0;
    mutable int scrollX_ = 0;
    mutable int firstLine_ = 0;
    int64_t lastTapMs_ = -10000;
    Point lastTapPos_{};
    bool submitted_ = false;
};

}  // namespace zk
