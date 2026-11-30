#include "ui/text_field.h"

#include <algorithm>

namespace zk {

namespace {

void popUtf8CodePoints(std::string& text, int count) {
    for (int i = 0; i < count && !text.empty(); ++i) {
        // Drop UTF-8 continuation bytes (10xxxxxx), then the lead byte.
        while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) text.pop_back();
        if (!text.empty()) text.pop_back();
    }
}

}  // namespace

void TextField::apply(const KeyEvent& k) {
    switch (k.code) {
        case KeyEvent::Code::Text:
            text_ += k.text;
            submitted_ = false;
            break;
        case KeyEvent::Code::Backspace:
            popUtf8CodePoints(text_, std::max(1, k.deleteBefore));
            submitted_ = false;
            break;
        case KeyEvent::Code::Replace:
            if (k.deleteBefore > 0) popUtf8CodePoints(text_, k.deleteBefore);
            text_ += k.text;
            submitted_ = false;
            break;
        case KeyEvent::Code::Return: submitted_ = true; break;
        case KeyEvent::Code::Escape: break;
    }
}

}  // namespace zk
