#include "ui/qr.h"

#include <algorithm>
#include <array>
#include <climits>

namespace zk {

namespace {

// ISO/IEC 18004 Table 9 parameters for Error Correction Level M, Versions 1..6.
// For versions 1..6 at EC-M, every block in a version has identical (data, ec) lengths.
struct VersionSpec {
    int version;
    int size;
    int totalCodewords;
    int ecPerBlock;
    int blocks;
    int alignCenter;  // 0 for version 1; {6, alignCenter} for versions 2..6
};

constexpr VersionSpec kSpecs[] = {
    {1, 21, 26, 10, 1, 0},
    {2, 25, 44, 16, 1, 18},
    {3, 29, 70, 26, 1, 22},
    {4, 33, 100, 18, 2, 26},
    {5, 37, 134, 24, 2, 30},
    {6, 41, 172, 16, 4, 34},
};

// GF(256) multiplication modulo x^8 + x^4 + x^3 + x^2 + 1 (0x11D).
uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) r ^= a;
        const bool hi = (a & 0x80) != 0;
        a = static_cast<uint8_t>(a << 1);
        if (hi) a ^= 0x1D;
        b >>= 1;
    }
    return r;
}

std::vector<uint8_t> rsGenerator(int degree) {
    std::vector<uint8_t> poly(static_cast<size_t>(degree), 0);
    poly.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            poly[j] = gfMul(poly[j], root);
            if (j + 1 < degree) poly[j] ^= poly[j + 1];
        }
        root = gfMul(root, 0x02);
    }
    return poly;
}

std::vector<uint8_t> rsRemainder(const uint8_t* data, size_t len, const std::vector<uint8_t>& gen) {
    std::vector<uint8_t> rem(gen.size(), 0);
    for (size_t i = 0; i < len; ++i) {
        const uint8_t factor = data[i] ^ rem[0];
        rem.erase(rem.begin());
        rem.push_back(0);
        for (size_t j = 0; j < gen.size(); ++j) rem[j] ^= gfMul(gen[j], factor);
    }
    return rem;
}

// Compute 15-bit format information for EC level M (bits 00) and mask 0..7.
uint16_t formatBits(int mask) {
    const uint32_t data = static_cast<uint32_t>((0b00 << 3) | (mask & 7));  // M = 00
    uint32_t rem = data << 10;
    for (int i = 4; i >= 0; --i) {
        if ((rem >> (i + 10)) & 1u) rem ^= (0x537u << i);
    }
    const uint32_t bits = ((data << 10) | rem) ^ 0x5412u;
    return static_cast<uint16_t>(bits);
}

void drawFunctionPatterns(int size, int alignCenter, std::vector<uint8_t>& mod, std::vector<uint8_t>& isFunc) {
    auto setFunc = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= size || y >= size) return;
        const size_t idx = static_cast<size_t>(y * size + x);
        mod[idx] = dark ? 1 : 0;
        isFunc[idx] = 1;
    };

    // Timing patterns
    for (int i = 0; i < size; ++i) {
        setFunc(6, i, (i % 2) == 0);
        setFunc(i, 6, (i % 2) == 0);
    }

    // Three 7x7 finder patterns + 1-module white separators
    auto finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                const int dist = std::max(std::abs(dx), std::abs(dy));
                const bool dark = (dist != 2 && dist != 4);
                setFunc(cx + dx, cy + dy, dark);
            }
        }
    };
    finder(3, 3);
    finder(size - 4, 3);
    finder(3, size - 4);

    // Alignment pattern (versions 2..6 have one alignment pattern at (alignCenter, alignCenter))
    if (alignCenter > 0) {
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                const int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(alignCenter + dx, alignCenter + dy, dist != 1);
            }
        }
    }

    // Reserve format info areas + dark module
    for (int i = 0; i <= 5; ++i) setFunc(8, i, false);
    setFunc(8, 7, false);
    setFunc(8, 8, false);
    setFunc(7, 8, false);
    for (int i = 9; i < 15; ++i) setFunc(14 - i, 8, false);
    for (int i = 0; i < 8; ++i) setFunc(size - 1 - i, 8, false);
    for (int i = 8; i < 15; ++i) setFunc(8, size - 15 + i, false);
    setFunc(8, size - 8, true);  // always dark
}

void writeFormatBits(int size, int mask, std::vector<uint8_t>& mod) {
    const uint16_t bits = formatBits(mask);
    auto put = [&](int x, int y, int bitIdx) {
        mod[static_cast<size_t>(y * size + x)] = static_cast<uint8_t>((bits >> bitIdx) & 1u);
    };
    // First copy around top-left finder
    for (int i = 0; i <= 5; ++i) put(8, i, i);
    put(8, 7, 6);
    put(8, 8, 7);
    put(7, 8, 8);
    for (int i = 9; i < 15; ++i) put(14 - i, 8, i);
    // Second copy along top-right & bottom-left
    for (int i = 0; i < 8; ++i) put(size - 1 - i, 8, i);
    for (int i = 8; i < 15; ++i) put(8, size - 15 + i, i);
    mod[static_cast<size_t>((size - 8) * size + 8)] = 1;
}

bool maskBit(int mask, int x, int y) {
    switch (mask) {
        case 0: return ((x + y) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((x + y) % 3) == 0;
        case 4: return (((y / 2) + (x / 3)) % 2) == 0;
        case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
        case 6: return ((((x * y) % 2) + ((x * y) % 3)) % 2) == 0;
        case 7: return ((((x + y) % 2) + ((x * y) % 3)) % 2) == 0;
        default: return false;
    }
}

int penaltyScore(int size, const std::vector<uint8_t>& mod) {
    auto at = [&](int x, int y) { return mod[static_cast<size_t>(y * size + x)] != 0; };
    int score = 0;

    // Rule 1: runs of 5+ same-color modules in rows & columns
    for (int y = 0; y < size; ++y) {
        bool cur = at(0, y);
        int run = 1;
        for (int x = 1; x < size; ++x) {
            if (at(x, y) == cur) {
                ++run;
            } else {
                if (run >= 5) score += 3 + (run - 5);
                cur = !cur;
                run = 1;
            }
        }
        if (run >= 5) score += 3 + (run - 5);
    }
    for (int x = 0; x < size; ++x) {
        bool cur = at(x, 0);
        int run = 1;
        for (int y = 1; y < size; ++y) {
            if (at(x, y) == cur) {
                ++run;
            } else {
                if (run >= 5) score += 3 + (run - 5);
                cur = !cur;
                run = 1;
            }
        }
        if (run >= 5) score += 3 + (run - 5);
    }

    // Rule 2: 2x2 same-color blocks
    for (int y = 0; y + 1 < size; ++y) {
        for (int x = 0; x + 1 < size; ++x) {
            const bool c = at(x, y);
            if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1)) score += 3;
        }
    }

    // Rule 3: finder-like 1:1:3:1:1 patterns with 4 light modules on either side
    auto check11 = [](const std::array<uint8_t, 11>& w) {
        constexpr std::array<uint8_t, 11> p1 = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
        constexpr std::array<uint8_t, 11> p2 = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
        return w == p1 || w == p2;
    };
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x + 10 < size; ++x) {
            std::array<uint8_t, 11> w{};
            for (int k = 0; k < 11; ++k) w[k] = at(x + k, y) ? 1 : 0;
            if (check11(w)) score += 40;
        }
    }
    for (int x = 0; x < size; ++x) {
        for (int y = 0; y + 10 < size; ++y) {
            std::array<uint8_t, 11> w{};
            for (int k = 0; k < 11; ++k) w[k] = at(x, y + k) ? 1 : 0;
            if (check11(w)) score += 40;
        }
    }

    // Rule 4: dark module balance
    int dark = 0;
    for (uint8_t m : mod) dark += (m != 0);
    const int total = size * size;
    const int k = std::abs(dark * 20 - total * 10) / total;
    score += k * 10;
    return score;
}

}  // namespace

std::optional<QrCode> encodeQr(const std::string& text) {
    if (text.empty() || text.size() > 106) return std::nullopt;

    const VersionSpec* spec = nullptr;
    for (const auto& s : kSpecs) {
        const int totalData = s.totalCodewords - s.blocks * s.ecPerBlock;
        // Byte mode header = 4 bits mode + 8 bits length (versions 1..9) + 4 bits terminator <= 2 bytes overhead
        if (static_cast<int>(text.size()) + 2 <= totalData) {
            spec = &s;
            break;
        }
    }
    if (!spec) return std::nullopt;

    const int totalData = spec->totalCodewords - spec->blocks * spec->ecPerBlock;
    const int dataPerBlock = totalData / spec->blocks;

    // 1. Build bit stream: Byte mode (0100) + 8-bit length + UTF-8 bytes + terminator + pad bytes
    std::vector<uint8_t> bits;
    bits.reserve(static_cast<size_t>(totalData) * 8);
    auto pushBits = [&](uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) bits.push_back(static_cast<uint8_t>((val >> i) & 1u));
    };
    pushBits(0b0100, 4);
    pushBits(static_cast<uint32_t>(text.size()), 8);
    for (unsigned char ch : text) pushBits(ch, 8);
    const size_t dataBitsCap = static_cast<size_t>(totalData) * 8;
    const size_t term = std::min<size_t>(4, dataBitsCap - bits.size());
    pushBits(0, static_cast<int>(term));
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> dataCodewords;
    dataCodewords.reserve(static_cast<size_t>(totalData));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; ++j) b = static_cast<uint8_t>((b << 1) | bits[i + j]);
        dataCodewords.push_back(b);
    }
    constexpr uint8_t kPad[2] = {0xEC, 0x11};
    for (size_t pi = 0; dataCodewords.size() < static_cast<size_t>(totalData); ++pi) {
        dataCodewords.push_back(kPad[pi & 1]);
    }

    // 2. Compute Reed-Solomon ECC per block and interleave codewords
    const auto gen = rsGenerator(spec->ecPerBlock);
    std::vector<std::vector<uint8_t>> dataBlocks(static_cast<size_t>(spec->blocks));
    std::vector<std::vector<uint8_t>> ecBlocks(static_cast<size_t>(spec->blocks));
    for (int b = 0; b < spec->blocks; ++b) {
        const size_t start = static_cast<size_t>(b * dataPerBlock);
        dataBlocks[b].assign(dataCodewords.begin() + static_cast<std::ptrdiff_t>(start),
                             dataCodewords.begin() + static_cast<std::ptrdiff_t>(start + dataPerBlock));
        ecBlocks[b] = rsRemainder(dataBlocks[b].data(), dataBlocks[b].size(), gen);
    }

    std::vector<uint8_t> interleaved;
    interleaved.reserve(static_cast<size_t>(spec->totalCodewords));
    for (int i = 0; i < dataPerBlock; ++i) {
        for (int b = 0; b < spec->blocks; ++b) interleaved.push_back(dataBlocks[b][i]);
    }
    for (int i = 0; i < spec->ecPerBlock; ++i) {
        for (int b = 0; b < spec->blocks; ++b) interleaved.push_back(ecBlocks[b][i]);
    }

    // 3. Place function patterns and data bits in standard zigzag order
    const int size = spec->size;
    std::vector<uint8_t> baseMod(static_cast<size_t>(size * size), 0);
    std::vector<uint8_t> isFunc(static_cast<size_t>(size * size), 0);
    drawFunctionPatterns(size, spec->alignCenter, baseMod, isFunc);

    size_t bitIdx = 0;
    const size_t totalBits = interleaved.size() * 8;
    for (int right = size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;  // skip vertical timing column
        for (int vert = 0; vert < size; ++vert) {
            const bool upward = (((right + 1) & 2) == 0);
            const int y = upward ? (size - 1 - vert) : vert;
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const size_t idx = static_cast<size_t>(y * size + x);
                if (isFunc[idx]) continue;
                bool dark = false;
                if (bitIdx < totalBits) {
                    dark = ((interleaved[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1u) != 0;
                    ++bitIdx;
                }
                baseMod[idx] = dark ? 1 : 0;
            }
        }
    }

    // 4. Pick the lowest-penalty mask among all 8 ISO mask patterns
    int bestPenalty = INT_MAX;
    std::vector<uint8_t> bestMod;
    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> cand = baseMod;
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const size_t idx = static_cast<size_t>(y * size + x);
                if (!isFunc[idx] && maskBit(mask, x, y)) cand[idx] ^= 1u;
            }
        }
        writeFormatBits(size, mask, cand);
        const int pen = penaltyScore(size, cand);
        if (pen < bestPenalty) {
            bestPenalty = pen;
            bestMod = std::move(cand);
        }
    }

    QrCode out;
    out.size = size;
    out.modules = std::move(bestMod);
    return out;
}

void drawQr(cairo_t* cr, const QrCode& qr, Rect area) {
    if (qr.size <= 0 || area.empty()) return;
    constexpr int kQuiet = 4;
    const int totalMods = qr.size + 2 * kQuiet;
    const int cell = std::max(1, std::min(area.w, area.h) / totalMods);
    const int drawPx = cell * totalMods;
    const int ox = area.x + (area.w - drawPx) / 2;
    const int oy = area.y + (area.h - drawPx) / 2;

    cairo_save(cr);
    cairo_set_antialias(cr, CAIRO_ANTIALIAS_NONE);
    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
    cairo_rectangle(cr, ox, oy, drawPx, drawPx);
    cairo_fill(cr);

    cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
    for (int y = 0; y < qr.size; ++y) {
        for (int x = 0; x < qr.size; ++x) {
            if (!qr.at(x, y)) continue;
            cairo_rectangle(cr, ox + (x + kQuiet) * cell, oy + (y + kQuiet) * cell, cell, cell);
        }
    }
    cairo_fill(cr);
    cairo_restore(cr);
}

}  // namespace zk
