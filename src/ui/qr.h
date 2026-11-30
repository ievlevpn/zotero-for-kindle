#pragma once
// Self-contained ISO/IEC 18004 QR Code encoder (byte mode, EC level M, versions 1–6: up to 106
// UTF-8 bytes) and crisp integer-aligned Cairo renderer for e-ink.

#include <cairo.h>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/geometry.h"

namespace zk {

struct QrCode {
    int size = 0;  // modules per side (21, 25, 29, 33, 37, or 41)
    std::vector<uint8_t> modules;  // size * size; 1 = dark, 0 = light

    bool at(int x, int y) const {
        return x >= 0 && y >= 0 && x < size && y < size && modules[static_cast<size_t>(y * size + x)] != 0;
    }
};

// Encodes `text` as a byte-mode QR code at error-correction level M. Returns nullopt if empty or >106 bytes.
std::optional<QrCode> encodeQr(const std::string& text);

// Draws `qr` centered in `area` with a >=4-module white quiet zone and razor-sharp integer modules.
void drawQr(cairo_t* cr, const QrCode& qr, Rect area);

}  // namespace zk
