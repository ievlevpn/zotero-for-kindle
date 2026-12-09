#include "ui/text_field.h"

#include <glib.h>

#include <algorithm>
#include <cstdlib>

namespace zk {

void TextField::setText(std::string t) {
    text_ = std::move(t);
    cursor_ = anchor_ = text_.size();
    scrollX_ = 0;
    firstLine_ = 0;
    lastTapMs_ = -10000;
    submitted_ = false;
}

size_t TextField::snapBoundary(size_t bytePos) const {
    size_t p = std::min(bytePos, text_.size());
    while (p > 0 && p < text_.size() && (static_cast<unsigned char>(text_[p]) & 0xC0) == 0x80) --p;
    return p;
}

size_t TextField::prevUtf8(size_t bytePos) const {
    size_t p = snapBoundary(bytePos);
    if (p == 0) return 0;
    --p;
    while (p > 0 && (static_cast<unsigned char>(text_[p]) & 0xC0) == 0x80) --p;
    return p;
}

size_t TextField::nextUtf8(size_t bytePos) const {
    size_t p = snapBoundary(bytePos);
    if (p >= text_.size()) return text_.size();
    ++p;
    while (p < text_.size() && (static_cast<unsigned char>(text_[p]) & 0xC0) == 0x80) ++p;
    return p;
}

void TextField::setCursor(size_t bytePos) {
    cursor_ = anchor_ = snapBoundary(bytePos);
}

void TextField::setSelection(size_t anchorByte, size_t cursorByte) {
    anchor_ = snapBoundary(anchorByte);
    cursor_ = snapBoundary(cursorByte);
}

void TextField::selectWordAt(size_t bytePos) {
    if (text_.empty()) return;
    size_t idx = snapBoundary(bytePos);
    if (idx == text_.size()) idx = prevUtf8(idx);
    auto charClass = [&](size_t p) -> int {
        const gunichar ch = g_utf8_get_char(text_.c_str() + p);
        if (g_unichar_isalnum(ch) || ch == '_') return 2;
        if (g_unichar_isspace(ch)) return 0;
        return 1;
    };
    if (charClass(idx) == 0 && idx > 0 && charClass(prevUtf8(idx)) == 2) idx = prevUtf8(idx);
    const int cls = charClass(idx);
    size_t start = idx;
    while (start > 0 && charClass(prevUtf8(start)) == cls) start = prevUtf8(start);
    size_t end = nextUtf8(idx);
    while (end < text_.size() && charClass(end) == cls) end = nextUtf8(end);
    anchor_ = start;
    cursor_ = end;
}

bool TextField::handleTap(size_t bytePos, Point pos, int64_t nowMs) {
    if (text_.empty()) {
        cursor_ = anchor_ = 0;
        lastTapMs_ = -10000;
        return false;
    }
    const bool isDouble = lastTapMs_ >= 0 && nowMs >= lastTapMs_ && (nowMs - lastTapMs_) <= 450 &&
                          std::abs(pos.x - lastTapPos_.x) <= 48 && std::abs(pos.y - lastTapPos_.y) <= 48;
    if (isDouble) {
        selectWordAt(bytePos);
        lastTapMs_ = -10000;
        return true;
    }
    setCursor(bytePos);
    lastTapMs_ = nowMs;
    lastTapPos_ = pos;
    return false;
}

void TextField::beginDrag(size_t startByte, size_t currentByte) {
    setSelection(startByte, currentByte);
    lastTapMs_ = -10000;
}

void TextField::updateDrag(size_t currentByte) {
    setSelection(anchor_, currentByte);
}

bool TextField::deleteSelection() {
    if (!hasSelection()) return false;
    const size_t a = selStart(), b = selEnd();
    text_.erase(a, b - a);
    cursor_ = anchor_ = a;
    return true;
}

void TextField::deleteBeforeCursor(int count) {
    size_t from = cursor_;
    for (int i = 0; i < count && from > 0; ++i) from = prevUtf8(from);
    if (from < cursor_) {
        text_.erase(from, cursor_ - from);
        cursor_ = anchor_ = from;
    }
}

void TextField::insertAtCursor(const std::string& s) {
    if (s.empty()) return;
    text_.insert(cursor_, s);
    cursor_ += s.size();
    anchor_ = cursor_;
}

void TextField::apply(const KeyEvent& k) {
    switch (k.code) {
        case KeyEvent::Code::Text:
            deleteSelection();
            insertAtCursor(k.text);
            submitted_ = false;
            break;
        case KeyEvent::Code::Backspace:
            if (!deleteSelection()) deleteBeforeCursor(std::max(1, k.deleteBefore));
            submitted_ = false;
            break;
        case KeyEvent::Code::Replace:
            if (!deleteSelection() && k.deleteBefore > 0) deleteBeforeCursor(k.deleteBefore);
            insertAtCursor(k.text);
            submitted_ = false;
            break;
        case KeyEvent::Code::Return: submitted_ = true; break;
        case KeyEvent::Code::Escape: break;
    }
}

}  // namespace zk
