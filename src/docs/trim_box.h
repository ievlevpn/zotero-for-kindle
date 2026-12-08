#pragma once
// Pixel-based PDF content detection for margin trimming.
// Works on digital PDFs (even with full-page white background fills) and scanned/tinted pages alike.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "core/geometry.h"
#include "docs/document.h"

namespace zk {

struct TrimBox {
    float x0 = 0.06f;
    float y0 = 0.06f;
    float x1 = 0.94f;
    float y1 = 0.94f;
    bool valid() const { return x1 > x0 && y1 > y0; }
};

inline bool detectInkBox(const uint8_t* pixels, int imgW, int imgH, int channels, Rect region, TrimBox& out) {
    if (!pixels || imgW <= 0 || imgH <= 0 || (channels != 1 && channels != 3)) return false;
    region = region.empty() ? Rect{0, 0, imgW, imgH} : region.intersected({0, 0, imgW, imgH});
    if (region.w < 8 || region.h < 8) return false;

    auto luma = [&](int x, int y) -> int {
        const size_t idx = (static_cast<size_t>(y) * imgW + x) * channels;
        if (channels == 1) return pixels[idx];
        return (77 * pixels[idx] + 150 * pixels[idx + 1] + 29 * pixels[idx + 2]) >> 8;
    };

    // Skip a 2-pixel rim on full pages to ignore thin scanner-edge artifacts without cutting real text.
    const int inset = (region.w > 60 && region.h > 60) ? 2 : 0;
    const int rx0 = region.x + inset;
    const int ry0 = region.y + inset;
    const int rx1 = region.x + region.w - inset;
    const int ry1 = region.y + region.h - inset;
    if (rx1 <= rx0 + 4 || ry1 <= ry0 + 4) return false;

    // Estimate paper luminance from perimeter samples (75th percentile resists dark banners on 1 edge).
    std::vector<int> border;
    border.reserve(160);
    const int bxStep = std::max(1, (rx1 - rx0) / 32);
    const int byStep = std::max(1, (ry1 - ry0) / 32);
    for (int x = rx0; x < rx1; x += bxStep) {
        border.push_back(luma(x, ry0));
        border.push_back(luma(x, ry1 - 1));
    }
    for (int y = ry0; y < ry1; y += byStep) {
        border.push_back(luma(rx0, y));
        border.push_back(luma(rx1 - 1, y));
    }
    std::sort(border.begin(), border.end());
    const int bg = std::clamp(border[(border.size() * 3) / 4], 180, 255);
    const int inkBelow = bg - 18;

    const int step = std::max(1, std::min(rx1 - rx0, ry1 - ry0) / 400);
    const int cols = (rx1 - rx0 + step - 1) / step;
    const int rows = (ry1 - ry0 + step - 1) / step;
    std::vector<int> rowDark(static_cast<size_t>(rows), 0);
    std::vector<int> colDark(static_cast<size_t>(cols), 0);

    for (int r = 0, y = ry0; y < ry1; ++r, y += step) {
        for (int c = 0, x = rx0; x < rx1; ++c, x += step) {
            if (luma(x, y) < inkBelow) {
                ++rowDark[static_cast<size_t>(r)];
                ++colDark[static_cast<size_t>(c)];
            }
        }
    }

    auto findSpan = [](const std::vector<int>& counts, int minHits, int& first, int& last) -> bool {
        first = -1;
        last = -1;
        for (int i = 0; i < static_cast<int>(counts.size()); ++i) {
            if (counts[static_cast<size_t>(i)] >= minHits) {
                if (first < 0) first = i;
                last = i;
            }
        }
        return first >= 0;
    };

    int r0 = -1, r1 = -1, c0 = -1, c1 = -1;
    // Prefer >= 2 dark pixels per row/column to ignore isolated 1-px scan dust, falling back to >= 1.
    if (!findSpan(rowDark, 2, r0, r1) && !findSpan(rowDark, 1, r0, r1)) return false;
    if (!findSpan(colDark, 2, c0, c1) && !findSpan(colDark, 1, c0, c1)) return false;

    const float px0 = static_cast<float>(rx0 + c0 * step - region.x);
    const float py0 = static_cast<float>(ry0 + r0 * step - region.y);
    const float px1 = static_cast<float>(std::min(rx1, rx0 + (c1 + 1) * step) - region.x);
    const float py1 = static_cast<float>(std::min(ry1, ry0 + (r1 + 1) * step) - region.y);

    out.x0 = std::clamp(px0 / region.w, 0.0f, 1.0f);
    out.y0 = std::clamp(py0 / region.h, 0.0f, 1.0f);
    out.x1 = std::clamp(px1 / region.w, 0.0f, 1.0f);
    out.y1 = std::clamp(py1 / region.h, 0.0f, 1.0f);
    return out.valid();
}

inline TrimBox suggestTrimBox(const PageImage& img, Rect pageBox = {}, float pad = 0.015f) {
    const bool rgb = !img.rgb.empty();
    const uint8_t* data = rgb ? img.rgb.data() : img.gray.data();
    const int channels = rgb ? 3 : 1;
    TrimBox box;
    if (!detectInkBox(data, img.width, img.height, channels, pageBox, box)) return TrimBox{};

    box.x0 = std::clamp(box.x0 - pad, 0.0f, 1.0f);
    box.y0 = std::clamp(box.y0 - pad, 0.0f, 1.0f);
    box.x1 = std::clamp(box.x1 + pad, 0.0f, 1.0f);
    box.y1 = std::clamp(box.y1 + pad, 0.0f, 1.0f);

    // Avoid collapsing onto a tiny stray element (e.g., a lone page number on a blank page).
    if (box.x1 - box.x0 < 0.15f && box.y1 - box.y0 < 0.15f) return TrimBox{};
    constexpr float kMinSpan = 0.20f;
    if (box.x1 - box.x0 < kMinSpan) {
        const float cx = (box.x0 + box.x1) * 0.5f;
        box.x0 = std::clamp(cx - kMinSpan * 0.5f, 0.0f, 1.0f - kMinSpan);
        box.x1 = box.x0 + kMinSpan;
    }
    if (box.y1 - box.y0 < kMinSpan) {
        const float cy = (box.y0 + box.y1) * 0.5f;
        box.y0 = std::clamp(cy - kMinSpan * 0.5f, 0.0f, 1.0f - kMinSpan);
        box.y1 = box.y0 + kMinSpan;
    }
    return box;
}

}  // namespace zk
