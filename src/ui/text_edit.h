#pragma once
// Shared gesture handling for editable single-line and multi-line TextFields:
// tap moves the cursor, double-tap selects the word, drag selects a range.

#include "screens/screen.h"
#include "ui/text.h"
#include "ui/text_field.h"

namespace zk {

inline bool handleSingleLineEditGesture(TextField& field, const Gesture& g, const TextStyle& style, Rect textBox,
                                        Rect hitBox, Rect damageRect, Nav& nav) {
    if (g.type == GestureType::Tap) {
        if (!hitBox.contains(g.pos)) return false;
        if (!field.text().empty()) {
            const size_t idx = hitTestSingleLine(field, style, textBox, g.pos);
            const int64_t t = g.downMs > 0 ? g.downMs : nav.nowMs();
            field.handleTap(idx, g.pos, t);
            nav.damage(damageRect, Waveform::Ui);
        }
        return true;
    }
    if (g.type == GestureType::DragStart) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t a = hitTestSingleLine(field, style, textBox, g.start);
            const size_t b = hitTestSingleLine(field, style, textBox, g.pos);
            field.beginDrag(a, b);
            nav.damage(damageRect, Waveform::Fast);
        }
        return true;
    }
    if (g.type == GestureType::DragMove) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t b = hitTestSingleLine(field, style, textBox, g.pos);
            if (b != field.cursor()) {
                field.updateDrag(b);
                nav.damage(damageRect, Waveform::Fast);
            }
        }
        return true;
    }
    if (g.type == GestureType::DragEnd) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t b = hitTestSingleLine(field, style, textBox, g.pos);
            field.updateDrag(b);
            nav.damage(damageRect, Waveform::Ui);
        }
        return true;
    }
    return false;
}

inline bool handleMultiLineEditGesture(TextField& field, const Gesture& g, const TextStyle& style, Rect textBox,
                                       int visibleLines, Rect hitBox, Rect damageRect, Nav& nav) {
    if (g.type == GestureType::Tap) {
        if (!hitBox.contains(g.pos)) return false;
        if (!field.text().empty()) {
            const size_t idx = hitTestMultiLine(field, style, textBox, visibleLines, g.pos);
            const int64_t t = g.downMs > 0 ? g.downMs : nav.nowMs();
            field.handleTap(idx, g.pos, t);
            nav.damage(damageRect, Waveform::Ui);
        }
        return true;
    }
    if (g.type == GestureType::DragStart) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t a = hitTestMultiLine(field, style, textBox, visibleLines, g.start);
            const size_t b = hitTestMultiLine(field, style, textBox, visibleLines, g.pos);
            field.beginDrag(a, b);
            nav.damage(damageRect, Waveform::Fast);
        }
        return true;
    }
    if (g.type == GestureType::DragMove) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t b = hitTestMultiLine(field, style, textBox, visibleLines, g.pos);
            if (b != field.cursor()) {
                field.updateDrag(b);
                nav.damage(damageRect, Waveform::Fast);
            }
        }
        return true;
    }
    if (g.type == GestureType::DragEnd) {
        if (!hitBox.contains(g.start)) return false;
        if (!field.text().empty()) {
            const size_t b = hitTestMultiLine(field, style, textBox, visibleLines, g.pos);
            field.updateDrag(b);
            nav.damage(damageRect, Waveform::Ui);
        }
        return true;
    }
    return false;
}

}  // namespace zk
