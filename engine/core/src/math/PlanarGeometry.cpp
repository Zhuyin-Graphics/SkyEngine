//
// Created on 2026/12/02.
//

#include <core/math/PlanarGeometry.h>

#include "PlanarGeometryInternal.h"
#include <numeric>

namespace sky {
    double PlanarSignedArea(std::span<const PlanarPoint> ring)
    {
        if (ring.size() < 3)
            return 0;
        // Shift to ring[0] so small polygons at large world offsets avoid catastrophic cancellation.
        const auto &origin = ring[0];
        double      area   = 0;
        for (size_t i = 1; i + 1 < ring.size(); ++i) {
            const auto &a = ring[i], &b = ring[i + 1];
            area += (a[0] - origin[0]) * (b[1] - origin[1]) - (a[1] - origin[1]) * (b[0] - origin[0]);
        }
        return area * .5;
    }
    bool ValidatePlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &l, bool convex, std::string &error)
    {
        if (!PlanarValidLimits(l, error))
            return false;
        if (ring.size() < 3 || ring.size() > l.maxVertices)
            return PlanarFail(error, "polygon: invalid vertex count");
        std::vector<PlanarIntPoint> p(ring.size());
        for (size_t i = 0; i < ring.size(); ++i)
            if (!PlanarConvert(ring[i], l, p[i], error))
                return false;
        struct EdgeBox {
            int64_t minX, maxX, minY, maxY;
        };
        std::vector<EdgeBox> boxes(p.size());
        for (size_t i = 0; i < p.size(); ++i) {
            const auto next = (i + 1) % p.size();
            boxes[i] = {std::min(p[i][0], p[next][0]), std::max(p[i][0], p[next][0]), std::min(p[i][1], p[next][1]), std::max(p[i][1], p[next][1])};
        }
        double area = 0;
        for (size_t i = 0; i < p.size(); ++i) {
            const auto next = (i + 1) % p.size(), after = (i + 2) % p.size();
            if (p[i] == p[next])
                return PlanarFail(error, "polygon: collapsed edge");
            const auto cross = PlanarCross(p[i], p[next], p[after]);
            if (convex && cross < 0)
                return PlanarFail(error, "polygon: unsupported concavity");
            if (cross == 0 && (p[next][0] - p[i][0]) * (p[after][0] - p[next][0]) + (p[next][1] - p[i][1]) * (p[after][1] - p[next][1]) < 0)
                return PlanarFail(error, "polygon: reversing edge");
            area += static_cast<double>(p[i][0] - p[0][0]) * static_cast<double>(p[next][1] - p[0][1]) -
                    static_cast<double>(p[i][1] - p[0][1]) * static_cast<double>(p[next][0] - p[0][0]);
            const auto &bi = boxes[i];
            for (size_t j = i + 1; j < p.size(); ++j) {
                const auto jnext = (j + 1) % p.size();
                if (j == next || jnext == i)
                    continue;
                const auto &bj = boxes[j];
                if (bi.maxX < bj.minX || bj.maxX < bi.minX || bi.maxY < bj.minY || bj.maxY < bi.minY)
                    continue;
                if (PlanarSegmentsIntersectInt(p[i], p[next], p[j], p[jnext]))
                    return PlanarFail(error, "polygon: self intersection");
            }
        }
        return area > 0 || PlanarFail(error, "polygon: expected positive CCW area");
    }
    bool SnapPlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &l, PlanarRing &out, std::string &error)
    {
        if (!ValidatePlanarRing(ring, l, false, error))
            return false;
        PlanarRing result;
        result.reserve(ring.size());
        for (const auto &p : ring) {
            PlanarIntPoint q{};
            if (!PlanarConvert(p, l, q, error))
                return false;
            result.push_back({q[0] * l.grid, q[1] * l.grid});
        }
        if (!ValidatePlanarRing(result, l, false, error))
            return false;
        out = std::move(result);
        return true;
    }
    bool SimplifyPlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &l, PlanarRing &out, std::string &error)
    {
        PlanarRing result;
        if (!SnapPlanarRing(ring, l, result, error))
            return false;
        bool changed = true;
        while (changed && result.size() > 3) {
            changed = false;
            for (size_t i = 0; i < result.size(); ++i) {
                PlanarIntPoint a{}, b{}, c{};
                if (!PlanarConvert(result[(i + result.size() - 1) % result.size()], l, a, error) || !PlanarConvert(result[i], l, b, error) ||
                    !PlanarConvert(result[(i + 1) % result.size()], l, c, error))
                    return false;
                if (PlanarCross(a, b, c) == 0) {
                    result.erase(result.begin() + static_cast<ptrdiff_t>(i));
                    changed = true;
                    break;
                }
            }
        }
        if (!ValidatePlanarRing(result, l, false, error))
            return false;
        out = std::move(result);
        return true;
    }
    bool PlanarSegmentsIntersect(
        const PlanarPoint &a, const PlanarPoint &b, const PlanarPoint &c, const PlanarPoint &d, const PlanarLimits &l, bool &out, std::string &error)
    {
        if (!PlanarValidLimits(l, error))
            return false;
        PlanarIntPoint x{}, y{}, z{}, w{};
        if (!PlanarConvert(a, l, x, error) || !PlanarConvert(b, l, y, error) || !PlanarConvert(c, l, z, error) || !PlanarConvert(d, l, w, error))
            return false;
        if (x == y || z == w)
            return PlanarFail(error, "polygon: zero segment");
        out = PlanarSegmentsIntersectInt(x, y, z, w);
        return true;
    }
    bool PlanarContains(std::span<const PlanarPoint> ring, const PlanarPoint &point, const PlanarLimits &l, bool &out, std::string &error)
    {
        if (!ValidatePlanarRing(ring, l, false, error))
            return false;
        PlanarIntPoint p{};
        if (!PlanarConvert(point, l, p, error))
            return false;
        bool inside = false;
        for (size_t i = 0; i < ring.size(); ++i) {
            PlanarIntPoint a{}, b{};
            if (!PlanarConvert(ring[i], l, a, error) || !PlanarConvert(ring[(i + 1) % ring.size()], l, b, error))
                return false;
            if (PlanarPointOnSegment(a, b, p)) {
                out = true;
                return true;
            }
            if ((a[1] > p[1]) != (b[1] > p[1])) {
                const auto side = PlanarCross(a, b, p);
                if ((b[1] > a[1] && side > 0) || (b[1] < a[1] && side < 0))
                    inside = !inside;
            }
        }
        out = inside;
        return true;
    }
    bool ClipPlanarHalfPlane(
        std::span<const PlanarPoint> ring, const PlanarPoint &a, const PlanarPoint &b, const PlanarLimits &l, PlanarRing &out, std::string &error)
    {
        if (!ValidatePlanarRing(ring, l, true, error))
            return false;
        PlanarIntPoint ia{}, ib{};
        if (!PlanarConvert(a, l, ia, error) || !PlanarConvert(b, l, ib, error))
            return false;
        if (ia == ib)
            return PlanarFail(error, "polygon: zero clip line");
        const PlanarPoint ca{ia[0] * l.grid, ia[1] * l.grid}, cb{ib[0] * l.grid, ib[1] * l.grid};
        PlanarRing        snapped;
        if (!SnapPlanarRing(ring, l, snapped, error))
            return false;
        PlanarRing result;
        const auto append = [&](const PlanarPoint &p) {
            PlanarIntPoint q{};
            if (!PlanarConvert(p, l, q, error))
                return false;
            const PlanarPoint x{q[0] * l.grid, q[1] * l.grid};
            if (result.empty() || result.back() != x)
                result.push_back(x);
            return result.size() <= l.maxVertices || PlanarFail(error, "polygon: clipped capacity exceeded");
        };
        for (size_t i = 0; i < snapped.size(); ++i) {
            const auto &x = snapped[i], &y = snapped[(i + 1) % snapped.size()];
            const auto  dx = PlanarCross(ca, cb, x), dy = PlanarCross(ca, cb, y);
            if (dx >= 0 && !append(x))
                return false;
            if ((dx < 0 && dy > 0) || (dx > 0 && dy < 0)) {
                const auto u = dx / (dx - dy);
                if (!append({x[0] + (y[0] - x[0]) * u, x[1] + (y[1] - x[1]) * u}))
                    return false;
            }
        }
        if (result.size() > 1 && result.front() == result.back())
            result.pop_back();
        if (result.size() < 3 || std::abs(PlanarSignedArea(result)) < l.grid * l.grid * .25)
            result.clear();
        else if (!ValidatePlanarRing(result, l, true, error))
            return false;
        out = std::move(result);
        return true;
    }
    bool TriangulatePlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &l, std::vector<PlanarTriangle> &out, std::string &error)
    {
        if (!ValidatePlanarRing(ring, l, false, error))
            return false;
        std::vector<PlanarIntPoint> q(ring.size());
        for (size_t i = 0; i < ring.size(); ++i)
            if (!PlanarConvert(ring[i], l, q[i], error))
                return false;
        std::vector<uint32_t> remaining(q.size());
        std::iota(remaining.begin(), remaining.end(), 0u);
        // Use exact int64 predicates and reflex-only AABB tests to prevent FP ear stalls.
        std::vector<uint32_t> reflex;
        const auto            refreshReflex = [&] {
            reflex.clear();
            const size_t n = remaining.size();
            for (size_t i = 0; i < n; ++i) {
                const auto a = remaining[(i + n - 1) % n], b = remaining[i], c = remaining[(i + 1) % n];
                if (PlanarCross(q[a], q[b], q[c]) <= 0)
                    reflex.push_back(b);
            }
        };
        refreshReflex();
        std::vector<PlanarTriangle> result;
        result.reserve(q.size() - 2);
        while (remaining.size() > 3) {
            bool         removed = false;
            const size_t n       = remaining.size();
            for (size_t i = 0; i < n; ++i) {
                const auto a = remaining[(i + n - 1) % n], b = remaining[i], c = remaining[(i + 1) % n];
                const auto area = PlanarCross(q[a], q[b], q[c]);
                if (area == 0) {
                    const int64_t dot = (q[b][0] - q[a][0]) * (q[c][0] - q[b][0]) + (q[b][1] - q[a][1]) * (q[c][1] - q[b][1]);
                    if (dot > 0) {
                        remaining.erase(remaining.begin() + static_cast<ptrdiff_t>(i));
                        removed = true;
                        break;
                    }
                    continue;
                }
                if (area < 0)
                    continue;
                const int64_t minX = std::min({q[a][0], q[b][0], q[c][0]}), maxX = std::max({q[a][0], q[b][0], q[c][0]});
                const int64_t minY = std::min({q[a][1], q[b][1], q[c][1]}), maxY = std::max({q[a][1], q[b][1], q[c][1]});
                bool          occupied = false;
                for (const auto j : reflex) {
                    if (j == a || j == b || j == c)
                        continue;
                    if (q[j][0] < minX || q[j][0] > maxX || q[j][1] < minY || q[j][1] > maxY)
                        continue;
                    if (PlanarCross(q[a], q[b], q[j]) >= 0 && PlanarCross(q[b], q[c], q[j]) >= 0 && PlanarCross(q[c], q[a], q[j]) >= 0) {
                        occupied = true;
                        break;
                    }
                }
                if (occupied)
                    continue;
                result.push_back({a, b, c});
                remaining.erase(remaining.begin() + static_cast<ptrdiff_t>(i));
                removed = true;
                break;
            }
            if (!removed)
                return PlanarFail(error, "polygon: triangulation stalled");
            refreshReflex();
        }
        if (remaining.size() != 3 || PlanarCross(q[remaining[0]], q[remaining[1]], q[remaining[2]]) <= 0)
            return PlanarFail(error, "polygon: degenerate final triangle");
        result.push_back({remaining[0], remaining[1], remaining[2]});
        out = std::move(result);
        return true;
    }
} // namespace sky
