//
// Created on 2026/12/13.
//

#pragma once

#include <core/math/PlanarGeometry.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace sky {
    using PlanarIntPoint = std::array<int64_t, 2>;

    inline bool PlanarFail(std::string &error, const char *why)
    {
        error = why;
        return false;
    }
    inline double PlanarCross(const PlanarPoint &a, const PlanarPoint &b, const PlanarPoint &c)
    {
        return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    }
    inline int64_t PlanarCross(const PlanarIntPoint &a, const PlanarIntPoint &b, const PlanarIntPoint &c)
    {
        return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    }
    inline bool PlanarValidLimits(const PlanarLimits &l, std::string &error)
    {
        return (std::isfinite(l.grid) && l.grid > 0 && std::isfinite(l.maxCoordinate) && l.maxCoordinate > 0 && l.maxCoordinate / l.grid <= 1e8 &&
                l.maxVertices >= 3 && l.maxVertices <= 4096) ||
               PlanarFail(error, "polygon: invalid numeric limits");
    }
    inline bool PlanarConvert(const PlanarPoint &p, const PlanarLimits &l, PlanarIntPoint &v, std::string &error)
    {
        for (size_t i = 0; i < 2; ++i) {
            if (!std::isfinite(p[i]) || std::abs(p[i]) > l.maxCoordinate)
                return PlanarFail(error, "polygon: coordinate outside range");
            v[i] = std::llround(p[i] / l.grid);
        }
        return true;
    }
    inline bool PlanarPointOnSegment(const PlanarIntPoint &a, const PlanarIntPoint &b, const PlanarIntPoint &p)
    {
        return PlanarCross(a, b, p) == 0 && p[0] >= std::min(a[0], b[0]) && p[0] <= std::max(a[0], b[0]) && p[1] >= std::min(a[1], b[1]) &&
               p[1] <= std::max(a[1], b[1]);
    }
    inline bool PlanarSegmentsIntersectInt(const PlanarIntPoint &a, const PlanarIntPoint &b, const PlanarIntPoint &c, const PlanarIntPoint &d)
    {
        const auto x = PlanarCross(a, b, c), y = PlanarCross(a, b, d), z = PlanarCross(c, d, a), w = PlanarCross(c, d, b);
        return PlanarPointOnSegment(a, b, c) || PlanarPointOnSegment(a, b, d) || PlanarPointOnSegment(c, d, a) || PlanarPointOnSegment(c, d, b) ||
               (((x < 0 && y > 0) || (x > 0 && y < 0)) && ((z < 0 && w > 0) || (z > 0 && w < 0)));
    }
    // Strip sub-grid reversing spikes produced when snapping a nearly pinched vertex.
    inline bool PlanarStripReversingSpikes(PlanarRing &clean, std::vector<uint32_t> *lineage, const PlanarLimits &l, std::string &error)
    {
        bool stripped = true;
        while (stripped && clean.size() >= 3) {
            stripped       = false;
            const size_t n = clean.size();
            for (size_t i = 0; i < n; ++i) {
                const size_t   prev = (i + n - 1) % n, next = (i + 1) % n;
                PlanarIntPoint a{}, b{}, c{};
                if (!PlanarConvert(clean[prev], l, a, error) || !PlanarConvert(clean[i], l, b, error) || !PlanarConvert(clean[next], l, c, error))
                    return false;
                if (PlanarCross(a, b, c) == 0 && (b[0] - a[0]) * (c[0] - b[0]) + (b[1] - a[1]) * (c[1] - b[1]) < 0) {
                    clean.erase(clean.begin() + static_cast<ptrdiff_t>(i));
                    if (lineage)
                        lineage->erase(lineage->begin() + static_cast<ptrdiff_t>(i));
                    stripped = true;
                    break;
                }
            }
        }
        return true;
    }
} // namespace sky
