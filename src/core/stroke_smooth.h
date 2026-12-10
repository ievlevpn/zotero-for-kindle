#pragma once
// Shared stroke smoothing, corner-preserving cubic Bézier path construction, and adaptive curve
// sampling for both Scribbles.pdf and handwritten PDF page ink.

#include <algorithm>
#include <cmath>
#include <vector>

namespace zk {

struct StrokeVec2 {
    double x = 0.0, y = 0.0;
    bool operator==(const StrokeVec2&) const = default;
};

struct StrokeCubic {
    StrokeVec2 c1, c2, end;
    bool line = false;  // true -> emit straight line to `end` (preserves sharp corners / endpoints)
};

namespace stroke_detail {

inline double pointToSegDistSq(StrokeVec2 p, StrokeVec2 a, StrokeVec2 b) {
    const double vx = b.x - a.x, vy = b.y - a.y;
    const double wx = p.x - a.x, wy = p.y - a.y;
    const double len2 = vx * vx + vy * vy;
    if (len2 <= 1e-12) return wx * wx + wy * wy;
    const double t = std::clamp((wx * vx + wy * vy) / len2, 0.0, 1.0);
    const double dx = wx - t * vx, dy = wy - t * vy;
    return dx * dx + dy * dy;
}

inline void dpSimplifyVec(const std::vector<StrokeVec2>& pts, size_t from, size_t to, double eps2,
                          std::vector<bool>& keep) {
    if (to <= from + 1) return;
    double best = -1.0;
    size_t idx = from;
    for (size_t i = from + 1; i < to; ++i) {
        const double d = pointToSegDistSq(pts[i], pts[from], pts[to]);
        if (d > best) {
            best = d;
            idx = i;
        }
    }
    if (best <= eps2) return;
    keep[idx] = true;
    dpSimplifyVec(pts, from, idx, eps2, keep);
    dpSimplifyVec(pts, idx, to, eps2, keep);
}

// Cosine of the forward-direction turn angle at vertex `b` (1 = straight, 0 = 90 deg, -1 = 180 deg cusp).
inline double turnCosine(StrokeVec2 a, StrokeVec2 b, StrokeVec2 c) {
    const double v1x = b.x - a.x, v1y = b.y - a.y;
    const double v2x = c.x - b.x, v2y = c.y - b.y;
    const double l1 = std::hypot(v1x, v1y), l2 = std::hypot(v2x, v2y);
    if (l1 <= 1e-6 || l2 <= 1e-6) return 1.0;
    return (v1x * v2x + v1y * v2y) / (l1 * l2);
}

inline void flattenCubic(StrokeVec2 p0, StrokeVec2 p1, StrokeVec2 p2, StrokeVec2 p3, double flat2, int depth,
                         std::vector<StrokeVec2>& out) {
    const double d1 = pointToSegDistSq(p1, p0, p3);
    const double d2 = pointToSegDistSq(p2, p0, p3);
    if (depth <= 0 || (d1 <= flat2 && d2 <= flat2)) {
        out.push_back(p3);
        return;
    }
    auto mid = [](StrokeVec2 a, StrokeVec2 b) { return StrokeVec2{(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}; };
    const StrokeVec2 p01 = mid(p0, p1);
    const StrokeVec2 p12 = mid(p1, p2);
    const StrokeVec2 p23 = mid(p2, p3);
    const StrokeVec2 p012 = mid(p01, p12);
    const StrokeVec2 p123 = mid(p12, p23);
    const StrokeVec2 p0123 = mid(p012, p123);
    flattenCubic(p0, p01, p012, p0123, flat2, depth - 1, out);
    flattenCubic(p0123, p123, p23, p3, flat2, depth - 1, out);
}

}  // namespace stroke_detail

// Corner-preserving 1-pass stroke smoothing + Douglas-Peucker simplification in pixel space.
inline std::vector<StrokeVec2> smoothStrokePoints(const std::vector<StrokeVec2>& raw, double dpTolerancePx = 0.45) {
    if (raw.size() <= 2) return raw;
    // Step 1: drop consecutive duplicate/near-duplicate points (< 0.5 px) so stylus jitter clusters don't kink curves.
    std::vector<StrokeVec2> dedup;
    dedup.reserve(raw.size());
    dedup.push_back(raw.front());
    for (size_t i = 1; i + 1 < raw.size(); ++i) {
        const double dx = raw[i].x - dedup.back().x;
        const double dy = raw[i].y - dedup.back().y;
        if (dx * dx + dy * dy >= 0.25) dedup.push_back(raw[i]);
    }
    if (std::hypot(raw.back().x - dedup.back().x, raw.back().y - dedup.back().y) > 1e-4 || dedup.size() == 1) {
        dedup.push_back(raw.back());
    }
    if (dedup.size() <= 2) return dedup;

    // Step 2: 1-pass corner-preserving [0.25, 0.5, 0.25] smoothing (keeps endpoints & sharp cusps crisp).
    std::vector<StrokeVec2> sm = dedup;
    for (size_t i = 1; i + 1 < dedup.size(); ++i) {
        if (stroke_detail::turnCosine(dedup[i - 1], dedup[i], dedup[i + 1]) < 0.2) continue;  // preserve sharp corners (v, z, 7, M)
        sm[i].x = 0.25 * dedup[i - 1].x + 0.5 * dedup[i].x + 0.25 * dedup[i + 1].x;
        sm[i].y = 0.25 * dedup[i - 1].y + 0.5 * dedup[i].y + 0.25 * dedup[i + 1].y;
    }

    // Step 3: gentle Douglas-Peucker simplification to stay compact while preserving curved fidelity.
    if (dpTolerancePx <= 0.0 || sm.size() <= 2) return sm;
    std::vector<bool> keep(sm.size(), false);
    keep.front() = keep.back() = true;
    stroke_detail::dpSimplifyVec(sm, 0, sm.size() - 1, dpTolerancePx * dpTolerancePx, keep);
    std::vector<StrokeVec2> out;
    out.reserve(sm.size());
    for (size_t i = 0; i < sm.size(); ++i)
        if (keep[i]) out.push_back(sm[i]);
    return out;
}

// Builds C1-continuous midpoint quadratic->cubic Bézier segments (preserving sharp cusps).
inline std::vector<StrokeCubic> buildSmoothStrokePath(const std::vector<StrokeVec2>& pts) {
    std::vector<StrokeCubic> out;
    if (pts.size() < 2) return out;
    if (pts.size() == 2) {
        out.push_back({pts[0], pts[1], pts[1], true});
        return out;
    }
    out.reserve(pts.size());
    StrokeVec2 cur = pts[0];
    for (size_t i = 1; i + 1 < pts.size(); ++i) {
        const StrokeVec2 q = pts[i];
        const StrokeVec2 next = pts[i + 1];
        // Preserve genuine sharp cusps (> ~99° turn) as crisp vertices.
        if (stroke_detail::turnCosine(pts[i - 1], q, next) < -0.15) {
            out.push_back({cur, q, q, true});
            cur = q;
            continue;
        }
        const StrokeVec2 mid{(q.x + next.x) * 0.5, (q.y + next.y) * 0.5};
        // Exact degree elevation of quadratic Bézier (cur, q, mid) to cubic Bézier (cur, c1, c2, mid).
        const StrokeVec2 c1{cur.x + (2.0 / 3.0) * (q.x - cur.x), cur.y + (2.0 / 3.0) * (q.y - cur.y)};
        const StrokeVec2 c2{mid.x + (2.0 / 3.0) * (q.x - mid.x), mid.y + (2.0 / 3.0) * (q.y - mid.y)};
        out.push_back({c1, c2, mid, false});
        cur = mid;
    }
    out.push_back({cur, pts.back(), pts.back(), true});
    return out;
}

// Adaptively flattens the smooth Bézier path to a sub-pixel polyline for formats that only accept
// point lists (e.g. Zotero's ink annotationPosition.paths). Straight lines & sharp corners stay
// sparse and crisp; curved bends are subdivided to within `flatnessPx`.
inline std::vector<StrokeVec2> sampleSmoothStrokePoints(const std::vector<StrokeVec2>& pts,
                                                        double flatnessPx = 0.25) {
    if (pts.size() <= 2) return pts;
    const auto segs = buildSmoothStrokePath(pts);
    std::vector<StrokeVec2> out;
    out.reserve(pts.size() * 2);
    out.push_back(pts[0]);
    const double flat2 = std::max(1e-4, flatnessPx * flatnessPx);
    StrokeVec2 cur = pts[0];
    for (const auto& seg : segs) {
        if (seg.line) {
            if (std::hypot(seg.end.x - cur.x, seg.end.y - cur.y) > 1e-4) out.push_back(seg.end);
        } else {
            stroke_detail::flattenCubic(cur, seg.c1, seg.c2, seg.end, flat2, 4, out);
        }
        cur = seg.end;
    }
    return out;
}

}  // namespace zk
