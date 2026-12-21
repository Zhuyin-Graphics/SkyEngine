//
// Created on 2026/12/02.
//

#include <algorithm>
#include <cmath>
#include <core/math/PlanarGeometry.h>
#include <gtest/gtest.h>
#include <limits>
#include <set>

namespace {
    using namespace sky;
    const PlanarRing square{{0, 0}, {10, 0}, {10, 10}, {0, 10}};
} // namespace
TEST(PlanarGeometry, ConvexInsetAndCollapse)
{
    PlanarRing  result;
    std::string error;
    ASSERT_TRUE(InsetConvexPlanarRing(square, 2, {}, result, error)) << error;
    EXPECT_NEAR(PlanarSignedArea(result), 36, 1e-8);
    const auto saved = result;
    EXPECT_FALSE(InsetConvexPlanarRing(square, 6, {}, result, error));
    EXPECT_EQ(result, saved);
    EXPECT_FALSE(InsetConvexPlanarRing({square.data(), square.size()}, std::numeric_limits<double>::infinity(), {}, result, error));
}
TEST(PlanarGeometry, RejectsInvalidTopologyAndBounds)
{
    std::string error;
    EXPECT_FALSE(ValidatePlanarRing(PlanarRing{{0, 0}, {10, 10}, {0, 10}, {10, 0}}, {}, false, error));
    EXPECT_FALSE(ValidatePlanarRing(PlanarRing{{0, 0}, {10, 0}, {10, 0}, {0, 10}}, {}, false, error));
    EXPECT_FALSE(ValidatePlanarRing(PlanarRing{{0, 0}, {10, 0}, {5, 5}, {10, 10}, {0, 10}}, {}, true, error));
    EXPECT_TRUE(ValidatePlanarRing(PlanarRing{{0, 0}, {2500, 0}, {0, 2500}}, {}, false, error)) << error;
    EXPECT_FALSE(ValidatePlanarRing(PlanarRing{{0, 0}, {20000, 0}, {0, 10}}, {}, false, error));
    PlanarLimits unsafe;
    unsafe.grid = 1e-12;
    EXPECT_FALSE(ValidatePlanarRing(square, unsafe, false, error));
}
TEST(PlanarGeometry, ClippedInsetRetainsLineageAfterShortEdgesDisappear)
{
    const PlanarRing      ring{{0, 0}, {1, 0}, {10, 0}, {10, 10}, {0, 10}};
    PlanarRing            inset;
    std::vector<uint32_t> owners;
    std::string           error;
    ASSERT_TRUE(ClipInsetConvexPlanarRing(ring, std::vector<double>(ring.size(), 2), {}, inset, owners, error)) << error;
    EXPECT_NEAR(PlanarSignedArea(inset), 36, 1e-8);
    ASSERT_EQ(owners.size(), inset.size());
    EXPECT_LT(inset.size(), ring.size());
    const auto saved       = inset;
    const auto savedOwners = owners;
    EXPECT_FALSE(ClipInsetConvexPlanarRing(ring, std::vector<double>(ring.size(), 6), {}, inset, owners, error));
    EXPECT_EQ(inset, saved);
    EXPECT_EQ(owners, savedOwners);
    EXPECT_FALSE(ClipInsetConvexPlanarRing(ring, std::vector<double>(2, 2), {}, inset, owners, error));
}
TEST(PlanarGeometry, ClippedInsetTracksDirectEdgeLineageOnGentleCurve)
{
    const PlanarRing      curved{{0, 0}, {5, 0}, {10, 0.25}, {15, 0.75}, {15, 15}, {0, 15}};
    PlanarRing            inset;
    std::vector<uint32_t> owners;
    std::string           error;
    ASSERT_TRUE(ClipInsetConvexPlanarRing(curved, std::vector<double>(curved.size(), 1.5), {}, inset, owners, error)) << error;
    ASSERT_EQ(inset.size(), owners.size());
    EXPECT_EQ(inset.size(), curved.size());
    for (size_t i = 0; i < owners.size(); ++i)
        EXPECT_LT(owners[i], curved.size());
    std::set<uint32_t> uniqueOwners(owners.begin(), owners.end());
    EXPECT_EQ(uniqueOwners.size(), curved.size());
}
TEST(PlanarGeometry, ClipAndContainment)
{
    PlanarRing  result;
    std::string error;
    ASSERT_TRUE(ClipPlanarHalfPlane(square, {4, 10}, {4, 0}, {}, result, error)) << error;
    EXPECT_NEAR(PlanarSignedArea(result), 60, 1e-8);
    bool inside = false;
    ASSERT_TRUE(PlanarContains(result, {4, 5}, {}, inside, error));
    EXPECT_TRUE(inside);
    ASSERT_TRUE(PlanarContains(result, {2, 5}, {}, inside, error));
    EXPECT_FALSE(inside);
    ASSERT_TRUE(ClipPlanarHalfPlane(square, {11, 10}, {11, 0}, {}, result, error));
    EXPECT_TRUE(result.empty());
}
TEST(PlanarGeometry, TriangulationConservesConcaveArea)
{
    const PlanarRing            ring{{0, 0}, {10, 0}, {10, 4}, {4, 4}, {4, 10}, {0, 10}};
    std::vector<PlanarTriangle> result;
    std::string                 error;
    ASSERT_TRUE(TriangulatePlanarRing(ring, {}, result, error)) << error;
    double area = 0;
    for (const auto &t : result) {
        const PlanarRing p{ring[t[0]], ring[t[1]], ring[t[2]]};
        EXPECT_GT(PlanarSignedArea(p), 0);
        area += PlanarSignedArea(p);
    }
    EXPECT_NEAR(area, PlanarSignedArea(ring), 1e-8);
}
TEST(PlanarGeometry, CollinearSamplesAndIntersection)
{
    const PlanarRing ring{{0, 0}, {5, 0}, {10, 0}, {10, 10}, {0, 10}};
    std::string      error;
    PlanarRing       inset;
    ASSERT_TRUE(InsetConvexPlanarRing(ring, 2, {}, inset, error)) << error;
    EXPECT_EQ(inset.size(), ring.size());
    std::vector<PlanarTriangle> triangles;
    ASSERT_TRUE(TriangulatePlanarRing(ring, {}, triangles, error)) << error;
    bool hit = false;
    ASSERT_TRUE(PlanarSegmentsIntersect({0, 0}, {10, 10}, {0, 10}, {10, 0}, {}, hit, error));
    EXPECT_TRUE(hit);
    ASSERT_TRUE(PlanarSegmentsIntersect({0, 0}, {10, 0}, {11, 0}, {12, 0}, {}, hit, error));
    EXPECT_FALSE(hit);
}

TEST(PlanarGeometry, SimplificationPreservesBoundaryAndFailureOutput)
{
    PlanarRing       output;
    std::string      error;
    const PlanarRing sampled{{0, 0}, {2, 0}, {5, 0}, {10, 0}, {10, 4}, {10, 10}, {0, 10}, {0, 3}};
    ASSERT_TRUE(SimplifyPlanarRing(sampled, {}, output, error)) << error;
    EXPECT_EQ(output, square);
    const auto saved = output;
    EXPECT_FALSE(SimplifyPlanarRing(PlanarRing{{0, 0}, {10, 10}, {0, 10}, {10, 0}}, {}, output, error));
    EXPECT_EQ(output, saved);
}
TEST(PlanarGeometry, SignedAreaRemainsAccurateAtLargeWorldOffset)
{
    const PlanarRing shifted{{2000.0, 2000.0}, {2000.1, 2000.0}, {2000.1, 2000.1}, {2000.0, 2000.1}};
    EXPECT_NEAR(PlanarSignedArea(shifted), 0.01, 1e-12);
}
TEST(PlanarGeometry, TriangulationHandlesConcaveRingWithCollinearEdgeVertices)
{
    const PlanarRing            ring{{0, 0}, {5, 0}, {10, 0}, {10, 4}, {7, 4}, {4, 4}, {4, 7}, {4, 10}, {0, 10}, {0, 5}};
    std::vector<PlanarTriangle> triangles;
    std::string                 error;
    ASSERT_TRUE(TriangulatePlanarRing(ring, {}, triangles, error)) << error;
    double area = 0;
    for (const auto &t : triangles) {
        const PlanarRing tri{ring[t[0]], ring[t[1]], ring[t[2]]};
        const auto       a = PlanarSignedArea(tri);
        EXPECT_GT(a, 0);
        area += a;
    }
    EXPECT_NEAR(area, PlanarSignedArea(ring), 1e-8);
}
TEST(PlanarGeometry, InsetSimpleHandlesLShapeAndWeightedEdges)
{
    const PlanarRing              lShape{{0, 0}, {20, 0}, {20, 8}, {8, 8}, {8, 20}, {0, 20}};
    std::vector<PlanarOffsetLoop> outputs;
    std::string                   error;
    ASSERT_TRUE(InsetSimplePlanarRing(lShape, std::vector<double>(lShape.size(), 2.0), {}, outputs, error)) << error;
    ASSERT_EQ(outputs.size(), 1u);
    EXPECT_EQ(outputs[0].ring.size(), 6u);
    EXPECT_NEAR(PlanarSignedArea(outputs[0].ring), 112.0, 1e-6);
    ASSERT_EQ(outputs[0].sourceEdges.size(), 6u);
    for (uint32_t i = 0; i < 6; ++i)
        EXPECT_EQ(outputs[0].sourceEdges[i], i);

    const std::vector<double> weighted{3.0, 1.0, 1.0, 1.0, 1.0, 1.0};
    ASSERT_TRUE(InsetSimplePlanarRing(lShape, weighted, {}, outputs, error)) << error;
    ASSERT_EQ(outputs.size(), 1u);
    // Bottom arm height shrinks from 8 to 4 (z: 3..7), x: 1..19 (72); upper wing x: 1..7, z: 7..19 (72) -> total 144.
    EXPECT_NEAR(PlanarSignedArea(outputs[0].ring), 144.0, 1e-6);
}
TEST(PlanarGeometry, InsetSimpleSplitsBarbellAndCollapsesThinArms)
{
    // Barbell: two 12x12 lobes linked by a 4 m tall neck that splits apart at inset 2.5 m.
    const PlanarRing barbell{{0, 0}, {12, 0}, {12, 4}, {20, 4}, {20, 0}, {32, 0}, {32, 12}, {20, 12}, {20, 8}, {12, 8}, {12, 12}, {0, 12}};
    std::vector<PlanarOffsetLoop> outputs;
    std::string                   error;
    ASSERT_TRUE(InsetSimplePlanarRing(barbell, std::vector<double>(barbell.size(), 2.5), {}, outputs, error)) << error;
    ASSERT_EQ(outputs.size(), 2u);
    double totalArea = 0;
    for (const auto &loop : outputs) {
        EXPECT_NEAR(PlanarSignedArea(loop.ring), 49.0, 1e-4);
        totalArea += PlanarSignedArea(loop.ring);
    }
    EXPECT_NEAR(totalArea, 98.0, 1e-4);

    // U-shape with two 6 m arms and an 8 m base: inset 3.5 m collapses both arms and retains the 23x1 base.
    const PlanarRing uShape{{0, 0}, {30, 0}, {30, 20}, {24, 20}, {24, 8}, {6, 8}, {6, 20}, {0, 20}};
    ASSERT_TRUE(InsetSimplePlanarRing(uShape, std::vector<double>(uShape.size(), 3.5), {}, outputs, error)) << error;
    ASSERT_EQ(outputs.size(), 1u);
    EXPECT_NEAR(PlanarSignedArea(outputs[0].ring), 23.0, 1e-4);

    const auto saved = outputs;
    EXPECT_FALSE(InsetSimplePlanarRing(uShape, std::vector<double>(uShape.size(), 5.0), {}, outputs, error));
    EXPECT_EQ(outputs.size(), saved.size());
}
TEST(PlanarGeometry, MinimumAreaOBBMatchesRotatedRectangleAndLShape)
{
    const double      c = std::cos(0.6457718232379019), s = std::sin(0.6457718232379019);
    const auto        rot = [&](double x, double y) -> PlanarPoint { return {x * c - y * s + 15.0, x * s + y * c - 7.0}; };
    PlanarRing        rect{rot(-6, -2.5), rot(6, -2.5), rot(6, 2.5), rot(-6, 2.5)};
    PlanarOrientedBox obb{}, rotatedObb{};
    std::string       error;
    ASSERT_TRUE(MinimumAreaPlanarOBB(rect, {}, obb, error)) << error;
    EXPECT_NEAR(obb.halfU, 6.0, 2e-3);
    EXPECT_NEAR(obb.halfV, 2.5, 2e-3);
    EXPECT_NEAR(obb.center[0], 15.0, 2e-3);
    EXPECT_NEAR(obb.center[1], -7.0, 2e-3);
    std::rotate(rect.begin(), rect.begin() + 2, rect.end());
    ASSERT_TRUE(MinimumAreaPlanarOBB(rect, {}, rotatedObb, error)) << error;
    EXPECT_NEAR(obb.axisU[0], rotatedObb.axisU[0], 1e-9);
    EXPECT_NEAR(obb.axisU[1], rotatedObb.axisU[1], 1e-9);

    const PlanarRing lShape{{0, 0}, {20, 0}, {20, 8}, {8, 8}, {8, 20}, {0, 20}};
    ASSERT_TRUE(MinimumAreaPlanarOBB(lShape, {}, obb, error)) << error;
    EXPECT_LE(4.0 * obb.halfU * obb.halfV, 400.0 + 1e-4);
    for (const auto &p : lShape) {
        const double du = std::abs((p[0] - obb.center[0]) * obb.axisU[0] + (p[1] - obb.center[1]) * obb.axisU[1]);
        const double dv = std::abs((p[0] - obb.center[0]) * obb.axisV[0] + (p[1] - obb.center[1]) * obb.axisV[1]);
        EXPECT_LE(du, obb.halfU + 1e-3);
        EXPECT_LE(dv, obb.halfV + 1e-3);
    }
}
TEST(PlanarGeometry, SplitSimplePolygonHandlesCollinearReflexEdgeAndMultiLoopSplit)
{
    const PlanarRing        lShape{{0, 0}, {20, 0}, {20, 8}, {8, 8}, {8, 20}, {0, 20}};
    std::vector<PlanarRing> leftLoops, rightLoops;
    std::string             error;
    // Split directly along the collinear reflex edge z = 8.
    ASSERT_TRUE(SplitSimplePlanarPolygon(lShape, {0, 8}, {20, 8}, {}, leftLoops, rightLoops, error)) << error;
    ASSERT_EQ(leftLoops.size(), 1u);
    ASSERT_EQ(rightLoops.size(), 1u);
    EXPECT_NEAR(PlanarSignedArea(leftLoops[0]), 96.0, 1e-4);
    EXPECT_NEAR(PlanarSignedArea(rightLoops[0]), 160.0, 1e-4);

    // Split U-shape across both arms: 2 disjoint top loops (6x8 each) + 1 bottom U-loop (area 336).
    const PlanarRing uShape{{0, 0}, {30, 0}, {30, 20}, {24, 20}, {24, 8}, {6, 8}, {6, 20}, {0, 20}};
    ASSERT_TRUE(SplitSimplePlanarPolygon(uShape, {0, 12}, {30, 12}, {}, leftLoops, rightLoops, error)) << error;
    ASSERT_EQ(leftLoops.size(), 2u);
    ASSERT_EQ(rightLoops.size(), 1u);
    EXPECT_NEAR(PlanarSignedArea(leftLoops[0]) + PlanarSignedArea(leftLoops[1]), 96.0, 1e-4);
    EXPECT_NEAR(PlanarSignedArea(rightLoops[0]), 288.0, 1e-4);
    EXPECT_NEAR(PlanarSignedArea(leftLoops[0]) + PlanarSignedArea(leftLoops[1]) + PlanarSignedArea(rightLoops[0]), PlanarSignedArea(uShape), 1e-4);

    const auto savedLeft = leftLoops;
    EXPECT_FALSE(SplitSimplePlanarPolygon(uShape, {5, 5}, {5, 5}, {}, leftLoops, rightLoops, error));
    EXPECT_EQ(leftLoops.size(), savedLeft.size());
}
