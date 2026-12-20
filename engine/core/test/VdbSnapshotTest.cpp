//
// Created on 2026/12/20.
//

#include <core/volume/VdbSnapshot.h>
#include <core/volume/VdbTree.h>
#include <core/volume/VdbTypes.h>

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace {

    using namespace sky;

    struct CustomNonGpuType {
        int16_t a = 0;
        int16_t b = 0;

        bool operator==(const CustomNonGpuType &rhs) const noexcept
        {
            return a == rhs.a && b == rhs.b;
        }
    };

    TEST(VdbSnapshotTest, RoundTripAllSupportedTypesDeterminismAndLifetimeIndependence)
    {
        // Float32: active zero, inactive non-background, negative zero, NaN payload, tiles, and tree destruction.
        const float nanPayload = std::bit_cast<float>(0x7fc00042u);
        VdbSnapshot floatSnap;
        {
            auto tree = std::make_unique<VdbTree<float>>(1.5f);
            ASSERT_EQ(tree->Fill(VdbIndexBox{-64, -64, -64, 0, 0, 0}, -2.0f, false), VdbStatus::Ok);
            ASSERT_EQ(tree->Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, 0.0f, true), VdbStatus::Ok);
            ASSERT_EQ(tree->SetVoxel(VdbCoord{1, 2, 3}, -0.0f, true), VdbStatus::Ok);
            ASSERT_EQ(tree->SetVoxel(VdbCoord{4, 5, 6}, nanPayload, true), VdbStatus::Ok);
            ASSERT_EQ(tree->SetVoxel(VdbCoord{70, -9, 12}, -5.5f, false), VdbStatus::Ok);
            ASSERT_EQ(BuildVdbSnapshot(*tree, floatSnap), VdbStatus::Ok);

            // Mutate tree after snapshot build; snapshot must stay untouched.
            ASSERT_EQ(tree->Clear(), VdbStatus::Ok);
        }

        ASSERT_TRUE(floatSnap.IsValid());
        EXPECT_EQ(floatSnap.GetHeader().magic, VDB_SNAPSHOT_MAGIC);
        EXPECT_EQ(floatSnap.GetHeader().version, VDB_SNAPSHOT_VERSION_V1);
        EXPECT_EQ(floatSnap.GetHeader().topologyProfile, VdbTopologyProfile::Compact64);
        EXPECT_EQ(floatSnap.GetHeader().valueType, VdbValueType::Float32);
        EXPECT_EQ(floatSnap.GetHeader().valueStride, 4u);
        EXPECT_EQ(floatSnap.GetHeader().rootSectionOffset % VDB_SNAPSHOT_SECTION_ALIGNMENT, 0u);
        EXPECT_EQ(floatSnap.GetHeader().internalSectionOffset % VDB_SNAPSHOT_SECTION_ALIGNMENT, 0u);
        EXPECT_EQ(floatSnap.GetHeader().leafSectionOffset % VDB_SNAPSHOT_SECTION_ALIGNMENT, 0u);

        VdbSnapshotView<float> fView;
        ASSERT_EQ(ValidateVdbSnapshot(floatSnap, fView), VdbStatus::Ok);
        ASSERT_TRUE(fView.IsValid());
        EXPECT_EQ(fView.GetBackground(), 1.5f);
        EXPECT_EQ(fView.Read(VdbCoord{-1, -1, -1}).value, -2.0f);
        EXPECT_FALSE(fView.Read(VdbCoord{-1, -1, -1}).active);
        EXPECT_EQ(std::bit_cast<uint32_t>(fView.Read(VdbCoord{0, 0, 0}).value), 0x00000000u);
        EXPECT_TRUE(fView.Read(VdbCoord{0, 0, 0}).active);
        EXPECT_EQ(std::bit_cast<uint32_t>(fView.Read(VdbCoord{1, 2, 3}).value), 0x80000000u);
        EXPECT_TRUE(fView.Read(VdbCoord{1, 2, 3}).active);
        EXPECT_EQ(std::bit_cast<uint32_t>(fView.Read(VdbCoord{4, 5, 6}).value), 0x7fc00042u);
        EXPECT_TRUE(fView.Read(VdbCoord{4, 5, 6}).active);
        EXPECT_EQ(fView.Read(VdbCoord{70, -9, 12}).value, -5.5f);
        EXPECT_FALSE(fView.Read(VdbCoord{70, -9, 12}).active);
        EXPECT_EQ(fView.Read(VdbCoord{999, 999, 999}).value, 1.5f);
        EXPECT_FALSE(fView.Read(VdbCoord{999, 999, 999}).active);

        // Int32 round-trip.
        VdbTree<int32_t> iTree(-7);
        ASSERT_EQ(iTree.SetVoxel(VdbCoord{-9, 0, 8}, std::numeric_limits<int32_t>::min(), true), VdbStatus::Ok);
        VdbSnapshot iSnap;
        ASSERT_EQ(BuildVdbSnapshot(iTree, iSnap), VdbStatus::Ok);
        VdbSnapshotView<int32_t> iView;
        ASSERT_EQ(ValidateVdbSnapshot(iSnap, iView), VdbStatus::Ok);
        EXPECT_EQ(iView.Read(VdbCoord{-9, 0, 8}).value, std::numeric_limits<int32_t>::min());
        EXPECT_TRUE(iView.Read(VdbCoord{-9, 0, 8}).active);
        EXPECT_EQ(iView.Read(VdbCoord{0, 0, 0}).value, -7);

        // Uint32 round-trip.
        VdbTree<uint32_t> uTree(0xDEADBEEFu);
        ASSERT_EQ(uTree.SetVoxel(VdbCoord{0, -1, 64}, 0u, true), VdbStatus::Ok);
        VdbSnapshot uSnap;
        ASSERT_EQ(BuildVdbSnapshot(uTree, uSnap), VdbStatus::Ok);
        VdbSnapshotView<uint32_t> uView;
        ASSERT_EQ(ValidateVdbSnapshot(uSnap, uView), VdbStatus::Ok);
        EXPECT_EQ(uView.Read(VdbCoord{0, -1, 64}).value, 0u);
        EXPECT_TRUE(uView.Read(VdbCoord{0, -1, 64}).active);
        EXPECT_EQ(uView.Read(VdbCoord{1, 1, 1}).value, 0xDEADBEEFu);

        // Float32x3 (Vector3) explicit 12-byte stride + byte determinism across opposite insertion orders.
        VdbTree<Vector3> vTreeA(Vector3(0.0f, 1.0f, -1.0f));
        VdbTree<Vector3> vTreeB(Vector3(0.0f, 1.0f, -1.0f));
        const Vector3    v1(1.25f, -0.0f, 3.5f);
        const Vector3    v2(-9.0f, 4.0f, 0.0f);
        ASSERT_EQ(vTreeA.SetVoxel(VdbCoord{128, 0, 0}, v1, true), VdbStatus::Ok);
        ASSERT_EQ(vTreeA.SetVoxel(VdbCoord{-65, -8, -1}, v2, false), VdbStatus::Ok);
        ASSERT_EQ(vTreeB.SetVoxel(VdbCoord{-65, -8, -1}, v2, false), VdbStatus::Ok);
        ASSERT_EQ(vTreeB.SetVoxel(VdbCoord{128, 0, 0}, v1, true), VdbStatus::Ok);
        ASSERT_EQ(vTreeA.Prune(), VdbStatus::Ok);
        ASSERT_EQ(vTreeB.Prune(), VdbStatus::Ok);

        VdbSnapshot vSnapA;
        VdbSnapshot vSnapB;
        ASSERT_EQ(BuildVdbSnapshot(vTreeA, vSnapA), VdbStatus::Ok);
        ASSERT_EQ(BuildVdbSnapshot(vTreeB, vSnapB), VdbStatus::Ok);
        EXPECT_EQ(vSnapA.GetHeader().valueType, VdbValueType::Float32x3);
        EXPECT_EQ(vSnapA.GetHeader().valueStride, 12u);
        ASSERT_EQ(vSnapA.GetByteSize(), vSnapB.GetByteSize());
        EXPECT_TRUE(std::equal(vSnapA.GetBytes().begin(), vSnapA.GetBytes().end(), vSnapB.GetBytes().begin()));

        VdbSnapshotView<Vector3> vView;
        ASSERT_EQ(ValidateVdbSnapshot(vSnapA, vView), VdbStatus::Ok);
        const auto rv1 = vView.Read(VdbCoord{128, 0, 0});
        EXPECT_EQ(rv1.value.x, 1.25f);
        EXPECT_EQ(std::bit_cast<uint32_t>(rv1.value.y), 0x80000000u);
        EXPECT_EQ(rv1.value.z, 3.5f);
        EXPECT_TRUE(rv1.active);
        const auto rv2 = vView.Read(VdbCoord{-65, -8, -1});
        EXPECT_EQ(rv2.value.x, -9.0f);
        EXPECT_EQ(rv2.value.y, 4.0f);
        EXPECT_FALSE(rv2.active);
    }

    TEST(VdbSnapshotTest, ExtremeInt32CoordinatesAndEmptySnapshotRoundTrip)
    {
        VdbTree<int32_t> emptyTree(5);
        VdbSnapshot      emptySnap;
        ASSERT_EQ(BuildVdbSnapshot(emptyTree, emptySnap), VdbStatus::Ok);
        EXPECT_EQ(emptySnap.GetByteSize(), VDB_SNAPSHOT_HEADER_BYTES);
        EXPECT_EQ(emptySnap.GetHeader().rootSectionOffset, 0u);
        EXPECT_EQ(emptySnap.GetHeader().internalSectionOffset, 0u);
        EXPECT_EQ(emptySnap.GetHeader().leafSectionOffset, 0u);

        VdbSnapshotView<int32_t> emptyView;
        ASSERT_EQ(ValidateVdbSnapshot(emptySnap, emptyView), VdbStatus::Ok);
        EXPECT_EQ(emptyView.Read(VdbCoord{0, 0, 0}).value, 5);
        EXPECT_FALSE(emptyView.Read(VdbCoord{0, 0, 0}).active);

        VdbTree<int32_t> extremeTree(0);
        const VdbCoord   cMin{std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::min()};
        const VdbCoord   cMax{std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max(), std::numeric_limits<int32_t>::max()};
        ASSERT_EQ(extremeTree.SetVoxel(cMin, 111, true), VdbStatus::Ok);
        ASSERT_EQ(extremeTree.SetVoxel(cMax, 222, true), VdbStatus::Ok);

        VdbSnapshot extremeSnap;
        ASSERT_EQ(BuildVdbSnapshot(extremeTree, extremeSnap), VdbStatus::Ok);
        VdbSnapshotView<int32_t> extremeView;
        ASSERT_EQ(ValidateVdbSnapshot(extremeSnap, extremeView), VdbStatus::Ok);
        EXPECT_EQ(extremeView.Read(cMin).value, 111);
        EXPECT_TRUE(extremeView.Read(cMin).active);
        EXPECT_EQ(extremeView.Read(cMax).value, 222);
        EXPECT_TRUE(extremeView.Read(cMax).active);
    }

    TEST(VdbSnapshotTest, UnsupportedTypeLayoutLimitAndErrorPreservesOutput)
    {
        VdbTree<float> validTree(2.0f);
        ASSERT_EQ(validTree.SetVoxel(VdbCoord{0, 0, 0}, 3.0f, true), VdbStatus::Ok);
        VdbSnapshot existingSnap;
        ASSERT_EQ(BuildVdbSnapshot(validTree, existingSnap), VdbStatus::Ok);
        const size_t savedSize = existingSnap.GetByteSize();

        VdbTree<double>           doubleTree(1.0);
        VdbTree<CustomNonGpuType> customTree;
        EXPECT_EQ(BuildVdbSnapshot(doubleTree, existingSnap), VdbStatus::UnsupportedType);
        EXPECT_EQ(BuildVdbSnapshot(customTree, existingSnap), VdbStatus::UnsupportedType);
        EXPECT_EQ(existingSnap.GetByteSize(), savedSize);

        VdbSnapshotView<int32_t> existingIntView;
        VdbTree<int32_t>         intTree(10);
        VdbSnapshot              intSnap;
        ASSERT_EQ(BuildVdbSnapshot(intTree, intSnap), VdbStatus::Ok);
        ASSERT_EQ(ValidateVdbSnapshot(intSnap, existingIntView), VdbStatus::Ok);

        // Validating a Float32 snapshot as Int32 fails and preserves existingIntView.
        EXPECT_EQ(ValidateVdbSnapshot(existingSnap, existingIntView), VdbStatus::UnsupportedType);
        ASSERT_TRUE(existingIntView.IsValid());
        EXPECT_EQ(existingIntView.GetBackground(), 10);

        // Layout size > 4 GiB must fail with LimitExceeded without mutating outHeader.
        VdbSnapshotHeader outHeader;
        outHeader.magic = 0x12345678u;
        EXPECT_EQ(TryComputeVdbSnapshotLayout(VdbValueType::Float32x3, 1u, 1u, 1000000u, outHeader), VdbStatus::LimitExceeded);
        EXPECT_EQ(outHeader.magic, 0x12345678u);
        EXPECT_EQ(TryComputeVdbSnapshotLayout(VdbValueType::END, 0u, 0u, 0u, outHeader), VdbStatus::UnsupportedType);
        EXPECT_EQ(outHeader.magic, 0x12345678u);
    }

    TEST(VdbSnapshotTest, CorruptedBufferFixturesAreRejectedAndPreserveValidView)
    {
        // Build a valid baseline snapshot with 3 roots: 1 root tile + 2 internals + 2 leaves.
        VdbTree<float> tree(0.0f);
        ASSERT_EQ(tree.Fill(VdbIndexBox{-64, 0, 0, 0, 64, 64}, 4.0f, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetVoxel(VdbCoord{0, 0, 0}, 1.0f, true), VdbStatus::Ok);
        ASSERT_EQ(tree.SetVoxel(VdbCoord{64, 0, 0}, 2.0f, true), VdbStatus::Ok);

        VdbSnapshot validSnap;
        ASSERT_EQ(BuildVdbSnapshot(tree, validSnap), VdbStatus::Ok);
        ASSERT_EQ(validSnap.GetHeader().rootCount, 3u);
        ASSERT_EQ(validSnap.GetHeader().internalCount, 2u);
        ASSERT_EQ(validSnap.GetHeader().leafCount, 2u);

        VdbSnapshotView<float> guardView;
        ASSERT_EQ(ValidateVdbSnapshot(validSnap, guardView), VdbStatus::Ok);

        const std::vector<uint8_t> goodBytes(validSnap.GetBytes().begin(), validSnap.GetBytes().end());
        const VdbSnapshotHeader    hdr = validSnap.GetHeader();

        auto expectReject = [&](const std::vector<uint8_t> &corrupt, VdbStatus expected, const char *label) {
            VdbSnapshotView<float> view = guardView;
            EXPECT_EQ(ValidateVdbSnapshot(corrupt, view), expected) << label;
            EXPECT_TRUE(view.IsValid()) << label;
            EXPECT_EQ(view.Read(VdbCoord{0, 0, 0}).value, 1.0f) << label;
        };

        // 1. Truncated header and truncated body.
        expectReject(std::vector<uint8_t>(goodBytes.begin(), goodBytes.begin() + 79), VdbStatus::InvalidBuffer, "truncated header");
        expectReject(std::vector<uint8_t>(goodBytes.begin(), goodBytes.end() - 1), VdbStatus::InvalidBuffer, "truncated body");

        // 2. Bad magic.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 0u, 0x11223344u);
            expectReject(b, VdbStatus::InvalidBuffer, "bad magic");
        }
        // 3. Unknown version.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 4u, 2u);
            expectReject(b, VdbStatus::UnsupportedFormat, "unknown version");
        }
        // 4. Topology profile END.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 8u, static_cast<uint32_t>(VdbTopologyProfile::END));
            expectReject(b, VdbStatus::UnsupportedFormat, "profile END");
        }
        // 5. ValueType END.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 12u, static_cast<uint32_t>(VdbValueType::END));
            expectReject(b, VdbStatus::UnsupportedType, "valueType END");
        }
        // 6. Wrong stride.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 16u, 8u);
            expectReject(b, VdbStatus::InvalidBuffer, "wrong stride");
        }
        // 7. Non-zero reserved header fields and unused background words.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 20u, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "header flags");
        }
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 28u, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "header reserved0");
        }
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 60u, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "unused bg word");
        }
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 72u, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "header reserved1");
        }
        // 8. Misaligned section offset.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 32u, hdr.rootSectionOffset + 4u);
            expectReject(b, VdbStatus::InvalidBuffer, "misaligned section");
        }
        // 9. Overlapping sections (point internalSectionOffset to rootSectionOffset).
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 40u, hdr.rootSectionOffset);
            expectReject(b, VdbStatus::InvalidBuffer, "overlapping sections");
        }
        // 10. Section count * recordSize overflow.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + 52u, 0x40000000u);
            expectReject(b, VdbStatus::InvalidBuffer, "leaf count overflow");
        }
        // 11. Trailing non-zero byte (with matching totalSize).
        {
            auto b = goodBytes;
            b.push_back(0xAAu);
            VdbWriteU32LE(b.data() + 24u, static_cast<uint32_t>(b.size()));
            expectReject(b, VdbStatus::InvalidBuffer, "non-zero trailing byte");
        }
        // 12. Unsorted root keys (swap root 0 and root 1).
        {
            auto b = goodBytes;
            for (uint32_t k = 0u; k < VDB_SNAPSHOT_ROOT_ENTRY_BYTES; ++k) {
                std::swap(b[hdr.rootSectionOffset + k], b[hdr.rootSectionOffset + VDB_SNAPSHOT_ROOT_ENTRY_BYTES + k]);
            }
            expectReject(b, VdbStatus::InvalidBuffer, "unsorted root keys");
        }
        // 13. Duplicate root keys.
        {
            auto b = goodBytes;
            for (uint32_t k = 0u; k < 12u; ++k) {
                b[hdr.rootSectionOffset + VDB_SNAPSHOT_ROOT_ENTRY_BYTES + k] = b[hdr.rootSectionOffset + k];
            }
            expectReject(b, VdbStatus::InvalidBuffer, "duplicate root keys");
        }
        // 14. Out-of-domain root block coordinate.
        {
            auto b = goodBytes;
            VdbWriteI32LE(b.data() + hdr.rootSectionOffset + 2u * VDB_SNAPSHOT_ROOT_ENTRY_BYTES,
                          std::numeric_limits<int32_t>::max());
            expectReject(b, VdbStatus::InvalidBuffer, "out-of-domain root block");
        }
        // 15. Root entry with both isChild and tileActive set.
        {
            auto b = goodBytes;
            const uint32_t r1 = hdr.rootSectionOffset + VDB_SNAPSHOT_ROOT_ENTRY_BYTES;
            VdbWriteU32LE(b.data() + r1 + 12u, VDB_SNAPSHOT_ROOT_FLAG_IS_CHILD | VDB_SNAPSHOT_ROOT_FLAG_TILE_ACTIVE);
            expectReject(b, VdbStatus::InvalidBuffer, "root isChild and tileActive");
        }
        // 16. Duplicate root child index (orphans internal 1).
        {
            auto b = goodBytes;
            const uint32_t r2 = hdr.rootSectionOffset + 2u * VDB_SNAPSHOT_ROOT_ENTRY_BYTES;
            VdbWriteU32LE(b.data() + r2 + 16u, 0u);
            expectReject(b, VdbStatus::InvalidBuffer, "duplicate internal index");
        }
        // 17. Internal childMask & tileActiveMask overlap.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + hdr.internalSectionOffset + VDB_SNAPSHOT_INTERNAL_ACTIVE_OFFSET, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "internal mask overlap");
        }
        // 18. Out-of-range leaf child index.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + hdr.internalSectionOffset + VDB_SNAPSHOT_INTERNAL_INDEX_OFFSET, 99u);
            expectReject(b, VdbStatus::InvalidBuffer, "leaf index out of range");
        }
        // 19. Non-zero tile value on child slot inside internal node.
        {
            auto b = goodBytes;
            VdbWriteU32LE(b.data() + hdr.internalSectionOffset + VDB_SNAPSHOT_INTERNAL_VALUE_OFFSET, 1u);
            expectReject(b, VdbStatus::InvalidBuffer, "non-zero payload on child slot");
        }
    }

    // Golden reference vector fixture for future GPU shader parity verification (CPU-only verified here).
    TEST(VdbSnapshotTest, ShaderReferenceQueryFixtureVectors)
    {
        VdbTree<float> tree(1.0f);
        ASSERT_EQ(tree.Fill(VdbIndexBox{-64, -64, -64, 0, 0, 0}, -1.0f, false), VdbStatus::Ok); // Root tile (inactive non-bg)
        ASSERT_EQ(tree.Fill(VdbIndexBox{0, 0, 0, 8, 8, 8}, 2.0f, true), VdbStatus::Ok);         // Internal tile (active)
        ASSERT_EQ(tree.SetVoxel(VdbCoord{8, 0, 0}, 0.0f, true), VdbStatus::Ok);                 // Leaf voxel (active zero)
        ASSERT_EQ(tree.SetVoxel(VdbCoord{9, 0, 0}, -0.0f, true), VdbStatus::Ok);                // Leaf voxel (-0.0f)
        ASSERT_EQ(tree.SetVoxel(VdbCoord{10, 0, 0}, -3.5f, false), VdbStatus::Ok);              // Leaf voxel (inactive non-bg)

        VdbSnapshot snap;
        ASSERT_EQ(BuildVdbSnapshot(tree, snap), VdbStatus::Ok);
        const VdbSnapshotHeader &h = snap.GetHeader();
        EXPECT_EQ(h.rootSectionOffset, 80u);
        EXPECT_EQ(h.rootCount, 2u);
        EXPECT_EQ(h.internalSectionOffset, 144u); // 80 + 2 * 32
        EXPECT_EQ(h.internalCount, 1u);
        EXPECT_EQ(h.leafSectionOffset, 4368u);    // 144 + 4224
        EXPECT_EQ(h.leafCount, 1u);
        EXPECT_EQ(h.totalSize, 6480u);            // 4368 + 2112

        VdbSnapshotView<float> view;
        ASSERT_EQ(ValidateVdbSnapshot(snap, view), VdbStatus::Ok);

        struct ExpectedQuery {
            VdbCoord coord;
            uint32_t expectedBits;
            bool     expectedActive;
        };
        const std::array<ExpectedQuery, 7> vectors = {{
            {VdbCoord{-1, -1, -1}, std::bit_cast<uint32_t>(-1.0f), false}, // Root tile
            {VdbCoord{-64, -64, -64}, std::bit_cast<uint32_t>(-1.0f), false},
            {VdbCoord{7, 7, 7}, std::bit_cast<uint32_t>(2.0f), true},      // Internal tile
            {VdbCoord{8, 0, 0}, 0x00000000u, true},                        // Active +0.0f
            {VdbCoord{9, 0, 0}, 0x80000000u, true},                        // Active -0.0f
            {VdbCoord{10, 0, 0}, std::bit_cast<uint32_t>(-3.5f), false},   // Inactive non-bg leaf
            {VdbCoord{64, 64, 64}, std::bit_cast<uint32_t>(1.0f), false},  // Background miss
        }};

        for (const auto &v : vectors) {
            const auto sample = view.Read(v.coord);
            EXPECT_EQ(std::bit_cast<uint32_t>(sample.value), v.expectedBits);
            EXPECT_EQ(sample.active, v.expectedActive);
        }
    }

} // namespace
