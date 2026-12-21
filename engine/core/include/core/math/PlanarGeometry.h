//
// Created on 2026/12/02.
//

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace sky {
    using PlanarPoint    = std::array<double, 2>;
    using PlanarRing     = std::vector<PlanarPoint>;
    using PlanarTriangle = std::array<uint32_t, 3>;
    struct PlanarLimits {
        double   grid = .001, maxCoordinate = 16384;
        uint32_t maxVertices = 4096;
    };
    double PlanarSignedArea(std::span<const PlanarPoint> ring);
    bool   ValidatePlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &limits, bool convex, std::string &error);
    bool   SnapPlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &limits, PlanarRing &output, std::string &error);
    bool   SimplifyPlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &limits, PlanarRing &output, std::string &error);
    bool   PlanarSegmentsIntersect(const PlanarPoint  &a,
                                   const PlanarPoint  &b,
                                   const PlanarPoint  &c,
                                   const PlanarPoint  &d,
                                   const PlanarLimits &limits,
                                   bool               &output,
                                   std::string        &error);
    bool   PlanarContains(std::span<const PlanarPoint> ring, const PlanarPoint &point, const PlanarLimits &limits, bool &output, std::string &error);
    // Rings are CCW. An empty clipped result is successful; invalid inputs preserve previous output.
    bool ClipPlanarHalfPlane(std::span<const PlanarPoint> ring,
                             const PlanarPoint           &a,
                             const PlanarPoint           &b,
                             const PlanarLimits          &limits,
                             PlanarRing                  &output,
                             std::string                 &error);
    bool
    InsetConvexPlanarRing(std::span<const PlanarPoint> ring, double distance, const PlanarLimits &limits, PlanarRing &output, std::string &error);
    bool InsetConvexPlanarRing(
        std::span<const PlanarPoint> ring, std::span<const double> distances, const PlanarLimits &limits, PlanarRing &output, std::string &error);
    // Clipping may consume short edges. Each output edge retains its original input edge index.
    bool ClipInsetConvexPlanarRing(std::span<const PlanarPoint> ring,
                                   std::span<const double>      distances,
                                   const PlanarLimits          &limits,
                                   PlanarRing                  &output,
                                   std::vector<uint32_t>       &sourceEdges,
                                   std::string                 &error);
    struct PlanarOffsetLoop {
        PlanarRing            ring;
        std::vector<uint32_t> sourceEdges;
    };
    // Weighted straight-skeleton inward offset supporting simple concave CCW rings and topological splits.
    bool InsetSimplePlanarRing(std::span<const PlanarPoint>   ring,
                               std::span<const double>        distances,
                               const PlanarLimits            &limits,
                               std::vector<PlanarOffsetLoop> &outputs,
                               std::string                   &error);
    struct PlanarOrientedBox {
        PlanarPoint center{};
        PlanarPoint axisU{};
        PlanarPoint axisV{};
        double      halfU = 0;
        double      halfV = 0;
    };
    // Exact minimum-area enclosing oriented box via convex hull rotating calipers; halfU >= halfV.
    bool MinimumAreaPlanarOBB(std::span<const PlanarPoint> ring, const PlanarLimits &limits, PlanarOrientedBox &output, std::string &error);
    // Splits any simple CCW polygon by directed line a->b into left (>= 0) and right (<= 0) CCW loops.
    bool SplitSimplePlanarPolygon(std::span<const PlanarPoint> ring,
                                  const PlanarPoint           &a,
                                  const PlanarPoint           &b,
                                  const PlanarLimits          &limits,
                                  std::vector<PlanarRing>     &leftLoops,
                                  std::vector<PlanarRing>     &rightLoops,
                                  std::string                 &error);
    bool
    TriangulatePlanarRing(std::span<const PlanarPoint> ring, const PlanarLimits &limits, std::vector<PlanarTriangle> &output, std::string &error);
} // namespace sky
