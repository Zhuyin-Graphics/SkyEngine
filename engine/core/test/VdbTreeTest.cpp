//
// Created on 2026/12/20.
//

#include <core/volume/VdbReadAccessor.h>
#include <core/volume/VdbTree.h>
#include <core/volume/VdbTypes.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <limits>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace sky::detail {
    struct VdbTreeTestAccess {
        template <typename T>
        static void SetRevision(VdbTree<T> &tree, uint64_t rev) noexcept
        {
            tree.revision = rev;
        }
    };
} // namespace sky::detail

namespace {

    using namespace sky;

    struct PaddedCustomVoxel {
        uint8_t tag = 0u;
        int32_t id  = 0;

        bool operator==(const PaddedCustomVoxel &rhs) const noexcept
        {
            return tag == rhs.tag && id == rhs.id;
        }
    };

    TEST(VdbTypesTest, FloorDivisionAndNegativeBoundaries)
    {
        struct Case {
            int32_t coord;
            int32_t expectedLeafOrigin;
            uint32_t expectedLeafLocal;
        };
        const std::array<Case, 8> cases = {{
            {-9, -16, 7u},
            {-8, -8, 0u},
            {-1, -8, 7u},
            {0, 0, 0u},
            {7, 0, 7u},
            {8, 8, 0u},
            {std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min(), 0u},
            {std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max() - 7, 7u},
        }};

        for (const auto &c : cases) {
            const VdbCoord   p{c.coord, c.coord, c.coord};
            const VdbCoord   leafOrigin = VdbLeafOrigin(p);
            const VdbAddress addr       = VdbDecomposeCoord(p);
            EXPECT_EQ(leafOrigin.x, c.expectedLeafOrigin);
            EXPECT_EQ(leafOrigin.y, c.expectedLeafOrigin);
            EXPECT_EQ(leafOrigin.z, c.expectedLeafOrigin);
            EXPECT_EQ(addr.leafVoxel, VdbLocalLinearIndex(c.expectedLeafLocal, c.expectedLeafLocal, c.expectedLeafLocal));
            EXPECT_GE(addr.rootBlock.x, VDB_ROOT_BLOCK_MIN);
            EXPECT_LE(addr.rootBlock.x, VDB_ROOT_BLOCK_MAX);
        }

        const VdbAddress minAddr = VdbDecomposeCoord(
            VdbCoord{std::numeric_limits<int32_t>::min(), -65, -64});
        EXPECT_EQ(minAddr.rootBlock.x, VDB_ROOT_BLOCK_MIN);
        EXPECT_EQ(minAddr.rootBlock.y, -2);
        EXPECT_EQ(minAddr.rootBlock.z, -1);

        const VdbAddress maxAddr = VdbDecomposeCoord(
            VdbCoord{std::numeric_limits<int32_t>::max(), 63, 64});
        EXPECT_EQ(maxAddr.rootBlock.x, VDB_ROOT_BLOCK_MAX);
        EXPECT_EQ(maxAddr.rootBlock.y, 0);
        EXPECT_EQ(maxAddr.rootBlock.z, 1);
    }

    TEST(VdbTypesTest, IndexBoxValidationVolumeAndCheckedOffset)
    {
        const VdbIndexBox maxVoxel{
            std::numeric_limits<int32_t>::max(),
            std::numeric_limits<int32_t>::max(),
            std::numeric_limits<int32_t>::max(),
            VDB_COORD_MAX_EXCLUSIVE,
            VDB_COORD_MAX_EXCLUSIVE,
            VDB_COORD_MAX_EXCLUSIVE,
        };
        EXPECT_EQ(ValidateVdbIndexBox(maxVoxel), VdbStatus::Ok);
        uint64_t vol = 99u;
        EXPECT_EQ(TryGetVdbIndexBoxVolume(maxVoxel, vol), VdbStatus::Ok);
        EXPECT_EQ(vol, 1u);

        const VdbIndexBox emptyAtMax{
            VDB_COORD_MAX_EXCLUSIVE, 0, 0, VDB_COORD_MAX_EXCLUSIVE, 1, 1,
        };
        EXPECT_EQ(ValidateVdbIndexBox(emptyAtMax), VdbStatus::Ok);
        EXPECT_TRUE(emptyAtMax.IsEmpty());
        EXPECT_EQ(TryGetVdbIndexBoxVolume(emptyAtMax, vol), VdbStatus::Ok);
        EXPECT_EQ(vol, 0u);

        const VdbIndexBox inverted{5, 0, 0, 4, 1, 1};
        const VdbIndexBox belowMin{VDB_COORD_MIN - 1, 0, 0, 0, 1, 1};
        const VdbIndexBox aboveMax{0, 0, 0, VDB_COORD_MAX_EXCLUSIVE + 1, 1, 1};
        EXPECT_EQ(ValidateVdbIndexBox(inverted), VdbStatus::InvalidRange);
        EXPECT_EQ(ValidateVdbIndexBox(belowMin), VdbStatus::InvalidRange);
        EXPECT_EQ(ValidateVdbIndexBox(aboveMax), VdbStatus::InvalidRange);

        const VdbIndexBox fullSpace{
            VDB_COORD_MIN, VDB_COORD_MIN, VDB_COORD_MIN,
            VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE,
        };
        vol = 777u;
        EXPECT_EQ(TryGetVdbIndexBoxVolume(fullSpace, vol), VdbStatus::Overflow);
        EXPECT_EQ(vol, 777u);

        VdbCoord outCoord{11, 22, 33};
        EXPECT_TRUE(TryOffsetVdbCoord(VdbCoord{10, -5, 0}, -10, 5, 3, outCoord));
        EXPECT_EQ(outCoord, (VdbCoord{0, 0, 3}));

        const VdbCoord saved = outCoord;
        EXPECT_FALSE(TryOffsetVdbCoord(VdbCoord{std::numeric_limits<int32_t>::max(), 0, 0}, 1, 0, 0, outCoord));
        EXPECT_FALSE(TryOffsetVdbCoord(VdbCoord{std::numeric_limits<int32_t>::min(), 0, 0}, -1, 0, 0, outCoord));
        EXPECT_FALSE(TryOffsetVdbCoord(VdbCoord{1, 0, 0}, std::numeric_limits<int64_t>::max(), 0, 0, outCoord));
        EXPECT_FALSE(TryOffsetVdbCoord(VdbCoord{-1, 0, 0}, std::numeric_limits<int64_t>::min(), 0, 0, outCoord));
        EXPECT_EQ(outCoord, saved);
    }

    TEST(VdbTypesTest, ExternalEnumDecodersAndCheckedArithmetic)
    {
        VdbStatus st = VdbStatus::Overflow;
        EXPECT_TRUE(TryDecodeVdbStatus(static_cast<uint64_t>(VdbStatus::RevisionExhausted), st));
        EXPECT_EQ(st, VdbStatus::RevisionExhausted);
        EXPECT_FALSE(TryDecodeVdbStatus(static_cast<uint64_t>(VdbStatus::END), st));
        EXPECT_FALSE(TryDecodeVdbStatus(256u, st)); // Must reject before narrowing to uint8_t.
        EXPECT_FALSE(TryDecodeVdbStatus(std::numeric_limits<uint64_t>::max(), st));
        EXPECT_EQ(st, VdbStatus::RevisionExhausted);

        VdbTopologyProfile profile = VdbTopologyProfile::Compact64;
        EXPECT_TRUE(TryDecodeVdbTopologyProfile(0u, profile));
        EXPECT_FALSE(TryDecodeVdbTopologyProfile(static_cast<uint64_t>(VdbTopologyProfile::END), profile));
        EXPECT_FALSE(TryDecodeVdbTopologyProfile(999u, profile));
        EXPECT_EQ(profile, VdbTopologyProfile::Compact64);

        VdbValueType vtype = VdbValueType::Uint32;
        EXPECT_TRUE(TryDecodeVdbValueType(static_cast<uint64_t>(VdbValueType::Float32x3), vtype));
        EXPECT_EQ(vtype, VdbValueType::Float32x3);
        EXPECT_FALSE(TryDecodeVdbValueType(static_cast<uint64_t>(VdbValueType::END), vtype));
        EXPECT_FALSE(TryDecodeVdbValueType(std::numeric_limits<uint64_t>::max(), vtype));
        EXPECT_EQ(vtype, VdbValueType::Float32x3);

        uint64_t out64 = 42u;
        EXPECT_FALSE(TryCheckedAddU64(std::numeric_limits<uint64_t>::max(), 1u, out64));
        EXPECT_EQ(out64, 42u);
        EXPECT_FALSE(TryCheckedMulU64(std::numeric_limits<uint64_t>::max() / 2u + 1u, 2u, out64));
        EXPECT_EQ(out64, 42u);

        uint32_t out32 = 17u;
        EXPECT_FALSE(TryCheckedAddU32(std::numeric_limits<uint32_t>::max(), 1u, out32));
        EXPECT_EQ(out32, 17u);
        EXPECT_FALSE(TryCheckedMulU32(0x10000u, 0x10000u, out32));
        EXPECT_EQ(out32, 17u);
    }

    TEST(VdbTreeTest, EmptyTreeDiscreteVoxelsAndNoAllocRead)
    {
        static_assert(!std::is_copy_constructible_v<VdbTree<int32_t>>);
        static_assert(!std::is_copy_assignable_v<VdbTree<int32_t>>);
        static_assert(!std::is_move_constructible_v<VdbTree<int32_t>>);
        static_assert(!std::is_move_assignable_v<VdbTree<int32_t>>);

        VdbTree<int32_t> tree(3);
        EXPECT_EQ(tree.GetBackground(), 3);
        EXPECT_TRUE(tree.IsEmpty());

        const auto emptySample = tree.Read(VdbCoord{100, -200, 300});
        EXPECT_EQ(emptySample.value, 3);
        EXPECT_FALSE(emptySample.active);
        EXPECT_TRUE(tree.IsEmpty());

        ASSERT_EQ(tree.SetVoxel(VdbCoord{-100, 5, 17}, 42, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetVoxel(VdbCoord{500, -9, 0}, -11, true), VdbStatus::Ok);
        const VdbTreeMemoryUsage beforeReads = tree.GetMemoryUsage();
        EXPECT_EQ(beforeReads.internalNodeCount, 2u);
        EXPECT_EQ(beforeReads.leafNodeCount, 2u);

        const auto a = tree.Read(VdbCoord{-100, 5, 17});
        const auto b = tree.Read(VdbCoord{500, -9, 0});
        const auto c = tree.Read(VdbCoord{0, 0, 0});
        const auto d = tree.Read(VdbCoord{-100, 6, 17});
        EXPECT_EQ(a.value, 42);
        EXPECT_TRUE(a.active);
        EXPECT_EQ(b.value, -11);
        EXPECT_TRUE(b.active);
        EXPECT_EQ(c.value, 3);
        EXPECT_FALSE(c.active);
        EXPECT_EQ(d.value, 3);
        EXPECT_FALSE(d.active);

        const VdbTreeMemoryUsage afterReads = tree.GetMemoryUsage();
        EXPECT_EQ(afterReads.internalNodeCount, beforeReads.internalNodeCount);
        EXPECT_EQ(afterReads.leafNodeCount, beforeReads.leafNodeCount);
        EXPECT_EQ(afterReads.rootTileCount, beforeReads.rootTileCount);
    }

    TEST(VdbTreeTest, OrthogonalValueAndActiveAndCustomStruct)
    {
        VdbTree<int32_t> tree(0);
        const VdbCoord   ptA{1, 2, 3};
        const VdbCoord   ptB{-4, -5, -6};
        const VdbCoord   ptC{10, 0, 0};

        ASSERT_EQ(tree.SetVoxel(ptA, 0, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetVoxel(ptB, -5, false), VdbStatus::Ok);

        const auto sA = tree.Read(ptA);
        const auto sB = tree.Read(ptB);
        EXPECT_EQ(sA.value, 0);
        EXPECT_TRUE(sA.active);
        EXPECT_EQ(sB.value, -5);
        EXPECT_FALSE(sB.active);

        uint32_t activeCount = 0u;
        uint32_t storedCount = 0u;
        tree.VisitActiveRegions([&](const VdbRegion<int32_t> &r) {
            ++activeCount;
            EXPECT_EQ(r.value, 0);
            EXPECT_TRUE(r.active);
        });
        tree.VisitStoredRegions([&](const VdbRegion<int32_t> &) { ++storedCount; });
        EXPECT_EQ(activeCount, 1u);
        EXPECT_EQ(storedCount, 2u);

        ASSERT_EQ(tree.SetVoxel(ptC, 7, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetActive(ptC, false), VdbStatus::Ok);
        EXPECT_EQ(tree.Read(ptC).value, 7);
        EXPECT_FALSE(tree.Read(ptC).active);

        ASSERT_EQ(tree.ResetVoxel(ptC), VdbStatus::Ok);
        EXPECT_EQ(tree.Read(ptC).value, 0);
        EXPECT_FALSE(tree.Read(ptC).active);

        // Activating a background voxel must allocate storage with background value.
        const VdbCoord bgPt{70, 70, 70};
        ASSERT_EQ(tree.SetActive(bgPt, true), VdbStatus::Ok);
        EXPECT_EQ(tree.Read(bgPt).value, 0);
        EXPECT_TRUE(tree.Read(bgPt).active);

        ASSERT_EQ(tree.Clear(), VdbStatus::Ok);
        EXPECT_TRUE(tree.IsEmpty());
        EXPECT_EQ(tree.GetBackground(), 0);
        EXPECT_EQ(tree.Read(ptB).value, 0);

        VdbTree<PaddedCustomVoxel> customTree(PaddedCustomVoxel{1u, -7});
        ASSERT_EQ(customTree.SetVoxel(VdbCoord{3, -2, 1}, PaddedCustomVoxel{9u, 123}, true), VdbStatus::Ok);
        const auto customSample = customTree.Read(VdbCoord{3, -2, 1});
        EXPECT_EQ(customSample.value.tag, 9u);
        EXPECT_EQ(customSample.value.id, 123);
        EXPECT_TRUE(customSample.active);
    }

    TEST(VdbTreeTest, TileSplitInheritanceExtremeCoordsAndInvalidRanges)
    {
        VdbTree<int32_t> tree(0);
        const VdbIndexBox rootBox{0, 0, 0, 64, 64, 64};
        ASSERT_EQ(tree.Fill(rootBox, 4, true), VdbStatus::Ok);
        const VdbTreeMemoryUsage tileUsage = tree.GetMemoryUsage();
        EXPECT_EQ(tileUsage.rootTileCount, 1u);
        EXPECT_EQ(tileUsage.internalNodeCount, 0u);
        EXPECT_EQ(tileUsage.leafNodeCount, 0u);

        const VdbCoord modified{10, 11, 12};
        ASSERT_EQ(tree.SetVoxel(modified, 8, false), VdbStatus::Ok);
        EXPECT_EQ(tree.Read(modified).value, 8);
        EXPECT_FALSE(tree.Read(modified).active);
        EXPECT_EQ(tree.Read(VdbCoord{10, 11, 13}).value, 4);
        EXPECT_TRUE(tree.Read(VdbCoord{10, 11, 13}).active);
        EXPECT_EQ(tree.Read(VdbCoord{63, 63, 63}).value, 4);
        EXPECT_TRUE(tree.Read(VdbCoord{63, 63, 63}).active);

        ASSERT_EQ(tree.Prune(), VdbStatus::Ok);
        EXPECT_EQ(tree.Read(modified).value, 8);
        EXPECT_FALSE(tree.Read(modified).active);
        EXPECT_EQ(tree.Read(VdbCoord{0, 0, 0}).value, 4);
        EXPECT_TRUE(tree.Read(VdbCoord{0, 0, 0}).active);

        // Last legal int32 coordinate via half-open INT32_MAX + 1 endpoint.
        const int64_t     maxI32 = static_cast<int64_t>(std::numeric_limits<int32_t>::max());
        const VdbIndexBox lastVoxel{maxI32, maxI32, maxI32, VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE};
        ASSERT_EQ(tree.Fill(lastVoxel, 99, true), VdbStatus::Ok);
        const auto lastSample = tree.Read(VdbCoord{
            std::numeric_limits<int32_t>::max(),
            std::numeric_limits<int32_t>::max(),
            std::numeric_limits<int32_t>::max(),
        });
        EXPECT_EQ(lastSample.value, 99);
        EXPECT_TRUE(lastSample.active);

        const uint64_t revBefore = tree.GetRevision();
        EXPECT_EQ(tree.Fill(VdbIndexBox{5, 0, 0, 4, 1, 1}, 1, true), VdbStatus::InvalidRange);
        EXPECT_EQ(tree.Fill(VdbIndexBox{0, 0, 0, VDB_COORD_MAX_EXCLUSIVE + 1, 1, 1}, 1, true), VdbStatus::InvalidRange);
        EXPECT_EQ(tree.GetRevision(), revBefore);
        EXPECT_EQ(tree.Read(modified).value, 8);

        // Valid empty range is a no-op.
        EXPECT_EQ(tree.Fill(VdbIndexBox{5, 5, 5, 5, 10, 10}, 123, true), VdbStatus::Ok);
        EXPECT_EQ(tree.GetRevision(), revBefore);
    }

    TEST(VdbTreeTest, HierarchicalFillAndAtomicGrowthBudget)
    {
        VdbTree<int32_t> tree(0);
        ASSERT_EQ(tree.SetVoxel(VdbCoord{0, 0, 0}, 5, true), VdbStatus::Ok);

        // Partial fill across a new root needs 1 root + 1 internal + 1 leaf = 3 nodes.
        VdbEditBudget tightBudget;
        tightBudget.maxTotalNewNodes = 2u;
        const uint64_t revBefore     = tree.GetRevision();
        EXPECT_EQ(tree.Fill(VdbIndexBox{100, 100, 100, 102, 102, 102}, 9, true, tightBudget), VdbStatus::LimitExceeded);
        EXPECT_EQ(tree.GetRevision(), revBefore);
        EXPECT_EQ(tree.Read(VdbCoord{100, 100, 100}).value, 0);
        EXPECT_FALSE(tree.Read(VdbCoord{100, 100, 100}).active);
        EXPECT_EQ(tree.Read(VdbCoord{0, 0, 0}).value, 5);

        // Full int32 space fill must reject in O(1) without allocating.
        const VdbIndexBox fullSpace{
            VDB_COORD_MIN, VDB_COORD_MIN, VDB_COORD_MIN,
            VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE, VDB_COORD_MAX_EXCLUSIVE,
        };
        EXPECT_EQ(tree.Fill(fullSpace, 1, true), VdbStatus::LimitExceeded);
        EXPECT_EQ(tree.GetRevision(), revBefore);

        // Clearing full int32 space to background/inactive touches only existing roots and succeeds.
        EXPECT_EQ(tree.Fill(fullSpace, 0, false), VdbStatus::Ok);
        EXPECT_TRUE(tree.IsEmpty());

        // Exact 8x8x8 aligned fill creates internal tile without allocating leaves.
        ASSERT_EQ(tree.Fill(VdbIndexBox{8, 8, 8, 16, 16, 16}, 7, true), VdbStatus::Ok);
        const VdbTreeMemoryUsage alignedUsage = tree.GetMemoryUsage();
        EXPECT_EQ(alignedUsage.internalNodeCount, 1u);
        EXPECT_EQ(alignedUsage.leafNodeCount, 0u);
    }

    TEST(VdbTreeTest, LosslessPrunePreservesInactiveNonBackgroundAndFloatBitPatterns)
    {
        // Inactive SDF interior (-1.0f) against positive background (+1.0f) must survive Prune.
        VdbTree<float> sdf(1.0f);
        ASSERT_EQ(sdf.Fill(VdbIndexBox{0, 0, 0, 64, 64, 64}, -1.0f, false), VdbStatus::Ok);
        ASSERT_EQ(sdf.SetVoxel(VdbCoord{5, 5, 5}, -2.0f, false), VdbStatus::Ok);
        ASSERT_EQ(sdf.SetVoxel(VdbCoord{5, 5, 5}, -1.0f, false), VdbStatus::Ok);
        ASSERT_EQ(sdf.Prune(), VdbStatus::Ok);

        const VdbTreeMemoryUsage sdfUsage = sdf.GetMemoryUsage();
        EXPECT_EQ(sdfUsage.rootTileCount, 1u);
        EXPECT_EQ(sdfUsage.internalNodeCount, 0u);
        EXPECT_EQ(sdfUsage.leafNodeCount, 0u);
        EXPECT_EQ(sdf.Read(VdbCoord{5, 5, 5}).value, -1.0f);
        EXPECT_FALSE(sdf.Read(VdbCoord{5, 5, 5}).active);

        // Restoring to background/inactive allows root removal.
        ASSERT_EQ(sdf.Fill(VdbIndexBox{0, 0, 0, 64, 64, 64}, 1.0f, false), VdbStatus::Ok);
        ASSERT_EQ(sdf.Prune(), VdbStatus::Ok);
        EXPECT_TRUE(sdf.IsEmpty());

        // Signed zero (+0.0f vs -0.0f) must not collapse.
        VdbTree<float> fpTree(0.0f);
        ASSERT_EQ(fpTree.Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, +0.0f, true), VdbStatus::Ok);
        ASSERT_EQ(fpTree.SetVoxel(VdbCoord{0, 0, 0}, -0.0f, true), VdbStatus::Ok);
        ASSERT_EQ(fpTree.Prune(), VdbStatus::Ok);
        EXPECT_EQ(std::bit_cast<uint32_t>(fpTree.Read(VdbCoord{0, 0, 0}).value), 0x80000000u);
        EXPECT_EQ(std::bit_cast<uint32_t>(fpTree.Read(VdbCoord{1, 0, 0}).value), 0x00000000u);

        // Distinct NaN payloads must not collapse, whereas identical NaN payload collapses losslessly.
        const float nanA = std::bit_cast<float>(0x7fc00001u);
        const float nanB = std::bit_cast<float>(0x7fc00002u);
        VdbTree<float> nanTree(0.0f);
        ASSERT_EQ(nanTree.Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, nanA, true), VdbStatus::Ok);
        ASSERT_EQ(nanTree.SetVoxel(VdbCoord{2, 2, 2}, nanB, true), VdbStatus::Ok);
        ASSERT_EQ(nanTree.Prune(), VdbStatus::Ok);
        EXPECT_EQ(std::bit_cast<uint32_t>(nanTree.Read(VdbCoord{0, 0, 0}).value), 0x7fc00001u);
        EXPECT_EQ(std::bit_cast<uint32_t>(nanTree.Read(VdbCoord{2, 2, 2}).value), 0x7fc00002u);

        ASSERT_EQ(nanTree.SetVoxel(VdbCoord{2, 2, 2}, nanA, true), VdbStatus::Ok);
        ASSERT_EQ(nanTree.Prune(), VdbStatus::Ok);
        EXPECT_EQ(nanTree.GetMemoryUsage().leafNodeCount, 0u);
        EXPECT_EQ(std::bit_cast<uint32_t>(nanTree.Read(VdbCoord{2, 2, 2}).value), 0x7fc00001u);

        // Active mismatch with equal value must not collapse.
        VdbTree<float> activeMix(0.0f);
        ASSERT_EQ(activeMix.Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, 5.0f, true), VdbStatus::Ok);
        ASSERT_EQ(activeMix.SetActive(VdbCoord{3, 3, 3}, false), VdbStatus::Ok);
        ASSERT_EQ(activeMix.Prune(), VdbStatus::Ok);
        EXPECT_EQ(activeMix.GetMemoryUsage().leafNodeCount, 1u);
        EXPECT_FALSE(activeMix.Read(VdbCoord{3, 3, 3}).active);
        EXPECT_TRUE(activeMix.Read(VdbCoord{4, 3, 3}).active);
    }

    TEST(VdbTreeTest, RegionVisitorsActiveBoundsAndCount)
    {
        VdbTree<int32_t> tree(0);

        VdbIndexBox preservedBounds{1, 2, 3, 4, 5, 6};
        EXPECT_FALSE(tree.TryGetActiveBounds(preservedBounds));
        EXPECT_EQ(preservedBounds, (VdbIndexBox{1, 2, 3, 4, 5, 6}));

        // Inactive non-background tile still yields no active bounds.
        ASSERT_EQ(tree.Fill(VdbIndexBox{-64, -64, -64, 0, 0, 0}, -9, false), VdbStatus::Ok);
        EXPECT_FALSE(tree.TryGetActiveBounds(preservedBounds));
        EXPECT_EQ(preservedBounds, (VdbIndexBox{1, 2, 3, 4, 5, 6}));
        uint64_t count = 99u;
        EXPECT_EQ(tree.TryGetActiveVoxelCount(count), VdbStatus::Ok);
        EXPECT_EQ(count, 0u);

        // Add single 8x8x8 active tile at [8, 16)^3.
        ASSERT_EQ(tree.Fill(VdbIndexBox{8, 8, 8, 16, 16, 16}, 4, true), VdbStatus::Ok);
        uint32_t activeCallbacks = 0u;
        tree.VisitActiveRegions([&](const VdbRegion<int32_t> &r) {
            ++activeCallbacks;
            EXPECT_TRUE(r.isTile);
            EXPECT_TRUE(r.active);
            EXPECT_EQ(r.value, 4);
            EXPECT_EQ(r.bounds, (VdbIndexBox{8, 8, 8, 16, 16, 16}));
        });
        EXPECT_EQ(activeCallbacks, 1u);

        EXPECT_EQ(tree.TryGetActiveVoxelCount(count), VdbStatus::Ok);
        EXPECT_EQ(count, 512u);

        VdbIndexBox activeBounds{};
        ASSERT_TRUE(tree.TryGetActiveBounds(activeBounds));
        EXPECT_EQ(activeBounds, (VdbIndexBox{8, 8, 8, 16, 16, 16}));

        // Stored visitor emits both the inactive root tile and active internal tile; early-stop works.
        uint32_t storedCallbacks = 0u;
        tree.VisitStoredRegions([&](const VdbRegion<int32_t> &) {
            ++storedCallbacks;
            return false;
        });
        EXPECT_EQ(storedCallbacks, 1u);
    }

    TEST(VdbTreeTest, ReadAccessorRelocatesAfterPruneAndRevisionExhaustionAndConcurrentRead)
    {
        VdbTree<float> tree(1.0f);
        ASSERT_EQ(tree.Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, 2.5f, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetVoxel(VdbCoord{1, 2, 3}, 9.0f, true), VdbStatus::Ok);

        VdbReadAccessor<float> accessor(tree);
        EXPECT_EQ(accessor.Read(VdbCoord{1, 2, 3}).value, 9.0f);

        // Restore uniform value and Prune so the cached LeafNode is destroyed.
        ASSERT_EQ(tree.SetVoxel(VdbCoord{1, 2, 3}, 2.5f, true), VdbStatus::Ok);
        ASSERT_EQ(tree.Prune(), VdbStatus::Ok);
        EXPECT_EQ(tree.GetMemoryUsage().leafNodeCount, 0u);

        const auto afterPrune = accessor.Read(VdbCoord{1, 2, 3});
        EXPECT_EQ(afterPrune.value, 2.5f);
        EXPECT_TRUE(afterPrune.active);
        EXPECT_EQ(accessor.GetCachedRevision(), tree.GetRevision());

        // Multi-threaded concurrent read with per-thread accessors.
        ASSERT_EQ(tree.SetVoxel(VdbCoord{-7, -3, -1}, -4.0f, true), VdbStatus::Ok);
        ASSERT_EQ(tree.Fill(VdbIndexBox{-64, 0, 0, 0, 64, 64}, 6.0f, false), VdbStatus::Ok);
        const VdbTreeMemoryUsage memBefore = tree.GetMemoryUsage();

        std::atomic<uint32_t> mismatches{0u};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                VdbReadAccessor<float> localAcc(tree);
                for (int i = 0; i < 500; ++i) {
                    const VdbCoord p{(i * 7 + t * 13) % 90 - 45, (i * 5 + t) % 20 - 10, (i * 3 + t * 11) % 30 - 15};
                    const auto     a = localAcc.Read(p);
                    const auto     b = tree.Read(p);
                    if (!VdbValueTraits<float>::EqualForPrune(a.value, b.value) || a.active != b.active) {
                        mismatches.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto &w : workers) {
            w.join();
        }
        EXPECT_EQ(mismatches.load(), 0u);
        EXPECT_EQ(tree.GetMemoryUsage().leafNodeCount, memBefore.leafNodeCount);

        // Revision exhaustion must reject every mutating call before modifying the tree.
        detail::VdbTreeTestAccess::SetRevision(tree, std::numeric_limits<uint64_t>::max());
        EXPECT_EQ(tree.SetVoxel(VdbCoord{1, 2, 3}, 99.0f, false), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.SetActive(VdbCoord{1, 2, 3}, false), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.ResetVoxel(VdbCoord{1, 2, 3}), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.Fill(VdbIndexBox{0, 0, 0, 4, 4, 4}, 0.0f, true), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.Prune(), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.Clear(), VdbStatus::RevisionExhausted);
        EXPECT_EQ(tree.Read(VdbCoord{1, 2, 3}).value, 2.5f);
        EXPECT_TRUE(tree.Read(VdbCoord{1, 2, 3}).active);
    }

    TEST(VdbTreeTest, FixedSeedDifferentialFuzzAgainstDenseReference)
    {
        constexpr int32_t MIN_X = -18;
        constexpr int32_t MAX_X = 18;
        constexpr int32_t MIN_Y = -10;
        constexpr int32_t MAX_Y = 10;
        constexpr int32_t MIN_Z = -18;
        constexpr int32_t MAX_Z = 18;
        constexpr int32_t SX    = MAX_X - MIN_X;
        constexpr int32_t SY    = MAX_Y - MIN_Y;
        constexpr int32_t SZ    = MAX_Z - MIN_Z;

        auto denseIndex = [](int32_t x, int32_t y, int32_t z) -> size_t {
            return static_cast<size_t>((x - MIN_X) + SX * ((y - MIN_Y) + SY * (z - MIN_Z)));
        };

        constexpr int32_t bg = -3;
        VdbTree<int32_t>  tree(bg);
        VdbReadAccessor<int32_t> acc(tree);
        std::vector<VdbSample<int32_t>> dense(static_cast<size_t>(SX) * SY * SZ, VdbSample<int32_t>{bg, false});

        std::mt19937 rng(0x5EED1234u);
        std::uniform_int_distribution<int32_t> distX(MIN_X, MAX_X - 1);
        std::uniform_int_distribution<int32_t> distY(MIN_Y, MAX_Y - 1);
        std::uniform_int_distribution<int32_t> distZ(MIN_Z, MAX_Z - 1);
        std::uniform_int_distribution<int32_t> distVal(-5, 5);
        std::uniform_int_distribution<int32_t> distOp(0, 9);

        for (int step = 0; step < 300; ++step) {
            const int32_t op = distOp(rng);
            if (op <= 3) {
                const VdbCoord p{distX(rng), distY(rng), distZ(rng)};
                const int32_t  v = distVal(rng);
                const bool     a = (rng() & 1u) != 0u;
                ASSERT_EQ(tree.SetVoxel(p, v, a), VdbStatus::Ok);
                dense[denseIndex(p.x, p.y, p.z)] = {v, a};
            } else if (op == 4) {
                const VdbCoord p{distX(rng), distY(rng), distZ(rng)};
                const bool     a = (rng() & 1u) != 0u;
                ASSERT_EQ(tree.SetActive(p, a), VdbStatus::Ok);
                dense[denseIndex(p.x, p.y, p.z)].active = a;
            } else if (op == 5) {
                const VdbCoord p{distX(rng), distY(rng), distZ(rng)};
                ASSERT_EQ(tree.ResetVoxel(p), VdbStatus::Ok);
                dense[denseIndex(p.x, p.y, p.z)] = {bg, false};
            } else if (op <= 8) {
                int32_t x0 = distX(rng);
                int32_t x1 = distX(rng);
                int32_t y0 = distY(rng);
                int32_t y1 = distY(rng);
                int32_t z0 = distZ(rng);
                int32_t z1 = distZ(rng);
                if (x0 > x1) std::swap(x0, x1);
                if (y0 > y1) std::swap(y0, y1);
                if (z0 > z1) std::swap(z0, z1);
                const int32_t v = distVal(rng);
                const bool    a = (rng() & 1u) != 0u;
                ASSERT_EQ(tree.Fill(VdbIndexBox{x0, y0, z0, x1 + 1, y1 + 1, z1 + 1}, v, a), VdbStatus::Ok);
                for (int32_t z = z0; z <= z1; ++z) {
                    for (int32_t y = y0; y <= y1; ++y) {
                        for (int32_t x = x0; x <= x1; ++x) {
                            dense[denseIndex(x, y, z)] = {v, a};
                        }
                    }
                }
            } else {
                ASSERT_EQ(tree.Prune(), VdbStatus::Ok);
            }

            if ((step % 50) == 49) {
                uint64_t expectedActive = 0u;
                for (int32_t z = MIN_Z; z < MAX_Z; ++z) {
                    for (int32_t y = MIN_Y; y < MAX_Y; ++y) {
                        for (int32_t x = MIN_X; x < MAX_X; ++x) {
                            const VdbCoord p{x, y, z};
                            const auto     ref = dense[denseIndex(x, y, z)];
                            const auto     got = tree.Read(p);
                            const auto     gotAcc = acc.Read(p);
                            ASSERT_EQ(got.value, ref.value) << "step=" << step;
                            ASSERT_EQ(got.active, ref.active) << "step=" << step;
                            ASSERT_EQ(gotAcc.value, ref.value) << "step=" << step;
                            ASSERT_EQ(gotAcc.active, ref.active) << "step=" << step;
                            if (ref.active) {
                                ++expectedActive;
                            }
                        }
                    }
                }
                uint64_t actualActive = 0u;
                ASSERT_EQ(tree.TryGetActiveVoxelCount(actualActive), VdbStatus::Ok);
                ASSERT_EQ(actualActive, expectedActive);

                uint64_t visitedActive = 0u;
                tree.VisitActiveRegions([&](const VdbRegion<int32_t> &r) {
                    uint64_t vol = 0u;
                    ASSERT_EQ(TryGetVdbIndexBoxVolume(r.bounds, vol), VdbStatus::Ok);
                    visitedActive += vol;
                });
                ASSERT_EQ(visitedActive, expectedActive);
            }
        }
    }

} // namespace
