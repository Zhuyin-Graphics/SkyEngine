//
// Created on 2026/12/21.
//

#include <aurora/shader/ShaderFileSystem.h>
#include <core/async/Task.h>
#include <core/math/MathUtil.h>
#include <framework/interface/Interface.h>
#include <framework/world/World.h>
#include <terrain/TerrainField.h>
#include <terrain/TerrainGenerator.h>
#include <terrain/TerrainRenderSink.h>
#include <terrain/TerrainSystem.h>
#include <terrain/adaptor/TerrainAtlasManager.h>
#include <terrain/adaptor/TerrainClipmap.h>
#include <terrain/adaptor/TerrainRenderFeature.h>

#include <cmath>
#include <cstring>
#include <gtest/gtest.h>

using namespace sky;
using namespace sky::terrain;

namespace {
    TerrainAssetData MakeMultiLodTerrainAsset(uint32_t tileSize, float resolution, uint32_t tilesX, uint32_t tilesY, uint32_t lodCount)
    {
        TerrainAssetData data;
        data.meta.tileSize     = tileSize;
        data.meta.resolution   = resolution;
        data.meta.heightFormat = TerrainHeightFormat::R32_SFLOAT;
        data.meta.heightScale  = 1.f;
        data.meta.heightOffset = 0.f;
        data.meta.tileCountX   = tilesX;
        data.meta.tileCountY   = tilesY;
        data.meta.layerCount   = 4u;
        data.meta.lodCount     = lodCount;

        const float tileWorld = data.meta.GetTileWorldSize();
        for (uint32_t ty = 0u; ty < tilesY; ++ty) {
            for (uint32_t tx = 0u; tx < tilesX; ++tx) {
                TerrainTilePayload tile;
                tile.coord = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};
                for (uint32_t lod = 0u; lod < lodCount; ++lod) {
                    const uint32_t    vertSize  = data.meta.GetLodVertexSize(lod);
                    const uint32_t    vertCount = vertSize * vertSize;
                    const float       step      = resolution * static_cast<float>(1u << lod);
                    TerrainLodPayload lp;
                    lp.height.resize(static_cast<size_t>(vertCount) * sizeof(float));
                    std::vector<uint8_t> splat(static_cast<size_t>(vertCount) * 4u, 0u);
                    for (uint32_t z = 0u; z < vertSize; ++z) {
                        for (uint32_t x = 0u; x < vertSize; ++x) {
                            const float wx  = static_cast<float>(tx) * tileWorld + static_cast<float>(x) * step;
                            const float wz  = static_cast<float>(ty) * tileWorld + static_cast<float>(z) * step;
                            const float h   = 10.f + 8.f * std::sin(wx * 0.05f) * std::cos(wz * 0.05f);
                            const size_t idx = static_cast<size_t>(z) * vertSize + x;
                            std::memcpy(lp.height.data() + idx * sizeof(float), &h, sizeof(float));
                            splat[idx * 4u + 0u] = 200u;
                            splat[idx * 4u + 2u] = 55u;
                        }
                    }
                    lp.splat.push_back(std::move(splat));
                    tile.lods.push_back(std::move(lp));
                }
                data.tiles.push_back(std::move(tile));

                TerrainTileInfo info{};
                info.coord    = {static_cast<int32_t>(tx), static_cast<int32_t>(ty)};
                info.lodCount = lodCount;
                info.hasData  = true;
                data.manifest.push_back(info);
            }
        }
        return data;
    }

    Matrix4 MakeLookAtView(const Vector3 &eye, const Vector3 &target, const Vector3 &up)
    {
        Vector3 z = eye - target;
        z.Normalize();
        Vector3 x = up.Cross(z);
        x.Normalize();
        Vector3 y = z.Cross(x);

        Matrix4 view = Matrix4::Identity();
        view[0]      = Vector4(x.x, y.x, z.x, 0.f);
        view[1]      = Vector4(x.y, y.y, z.y, 0.f);
        view[2]      = Vector4(x.z, y.z, z.z, 0.f);
        view[3]      = Vector4(-x.Dot(eye), -y.Dot(eye), -z.Dot(eye), 1.f);
        return view;
    }

    Matrix4 MakePerspectiveProj(float fovYRad, float aspect, float nearZ, float farZ)
    {
        const float f   = 1.f / std::tan(fovYRad * 0.5f);
        Matrix4     out = {};
        out[0][0]       = f / aspect;
        out[1][1]       = f;
        out[2][2]       = farZ / (nearZ - farZ);
        out[2][3]       = -1.f;
        out[3][2]       = (nearZ * farZ) / (nearZ - farZ);
        return out;
    }
} // namespace

TEST(TerrainClipmapTest, BlockMeshGeneratesSurfaceAndSkirts)
{
    const TerrainClipmapMesh noSkirt = BuildTerrainClipmapBlockMesh(16u, false);
    EXPECT_EQ(noSkirt.blockQuads, 16u);
    EXPECT_FALSE(noSkirt.hasSkirts);
    EXPECT_EQ(noSkirt.vertices.size(), 17u * 17u);
    EXPECT_EQ(noSkirt.indices.size(), 16u * 16u * 6u);
    for (const auto &v : noSkirt.vertices) {
        EXPECT_FLOAT_EQ(v.skirtFlag, 0.f);
    }

    const TerrainClipmapMesh withSkirt = BuildTerrainClipmapBlockMesh(16u, true);
    EXPECT_TRUE(withSkirt.hasSkirts);
    EXPECT_EQ(withSkirt.vertices.size(), 17u * 17u + 4u * 17u);
    EXPECT_EQ(withSkirt.indices.size(), 16u * 16u * 6u + 4u * 16u * 6u);
    uint32_t skirtCount = 0u;
    for (const auto &v : withSkirt.vertices) {
        if (v.skirtFlag > 0.5f) {
            ++skirtCount;
        }
    }
    EXPECT_EQ(skirtCount, 4u * 17u);
    for (const uint32_t idx : withSkirt.indices) {
        EXPECT_LT(idx, withSkirt.vertices.size());
    }
}

TEST(TerrainClipmapTest, NestedRingsSnapToGridWithoutOverlapAndMapToTileLods)
{
    TerrainMeta meta;
    meta.tileSize   = 64u;
    meta.resolution = 1.f;
    meta.lodCount   = 3u;

    const auto blocks = BuildTerrainClipmapBlocks(meta, Vector3(37.3f, 20.f, -51.8f), 4u, 16u);
    // Level 0 = 64 blocks, Levels 1..3 = 48 blocks each -> 208 blocks total.
    ASSERT_EQ(blocks.size(), 64u + 48u * 3u);

    std::array<uint32_t, 4> counts{};
    for (const auto &b : blocks) {
        const uint32_t level = static_cast<uint32_t>(b.b0.w + 0.5f);
        ASSERT_LT(level, 4u);
        ++counts[level];
        // Preferred LOD clamps to meta.lodCount - 1 (= 2) for level 3.
        const uint32_t prefLod = static_cast<uint32_t>(b.b1.w + 0.5f);
        EXPECT_EQ(prefLod, std::min(level, 2u));

        // Center must be snapped to 2 * blockWorldSize.
        const float blockWorld = 16.f * b.b0.z;
        const float snapStep   = 2.f * blockWorld;
        EXPECT_NEAR(std::fmod(std::fabs(b.b1.x), snapStep), 0.f, 1e-3f);
        EXPECT_NEAR(std::fmod(std::fabs(b.b1.y), snapStep), 0.f, 1e-3f);
    }
    EXPECT_EQ(counts[0], 64u);
    EXPECT_EQ(counts[1], 48u);
    EXPECT_EQ(counts[2], 48u);
    EXPECT_EQ(counts[3], 48u);
}

TEST(TerrainAtlasManagerTest, PerLodSlotAllocationReuseAndGpuHashTableLookup)
{
    TerrainMeta meta;
    meta.tileSize   = 16u; // LOD0 = 17x17, LOD1 = 9x9, LOD2 = 5x5
    meta.resolution = 1.f;
    meta.lodCount   = 3u;

    TerrainAtlasManager atlas;
    atlas.Configure(meta, 256u, 256u);
    EXPECT_EQ(atlas.GetLodCount(), 3u);
    const uint32_t cap0 = atlas.GetSlotCapacity(0u);
    const uint32_t cap1 = atlas.GetSlotCapacity(1u);
    EXPECT_GT(cap0, 0u);
    EXPECT_GT(cap1, cap0);

    auto makeTile = [&](int32_t x, int32_t y, uint32_t lod, float h) {
        TerrainRenderTileLodData t;
        t.coord      = {x, y};
        t.lod        = lod;
        t.vertexSize = meta.GetLodVertexSize(lod);
        t.minHeight  = h;
        t.maxHeight  = h + 5.f;
        t.heights.assign(static_cast<size_t>(t.vertexSize) * t.vertexSize, h);
        return t;
    };

    ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(0, 0, 0u, 10.f)));
    ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(1, 0, 0u, 12.f)));
    ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(0, 0, 1u, 10.f)));
    EXPECT_EQ(atlas.GetResidentCount(), 3u);
    EXPECT_EQ(atlas.GetFreeSlotCount(0u), cap0 - 2u);

    TerrainAtlasSlot slotA{}, slotB{};
    ASSERT_TRUE(atlas.GetSlot({0, 0}, 0u, slotA));
    ASSERT_TRUE(atlas.GetSlot({1, 0}, 0u, slotB));
    EXPECT_NE(slotA.slotIndex, slotB.slotIndex);

    const auto uploads = atlas.ConsumePendingUploads();
    ASSERT_EQ(uploads.size(), 3u);
    // Synthesized RGBA8 splat must be filled when tile.splatRgba is empty.
    EXPECT_EQ(uploads[0].splatRgba.size(), static_cast<size_t>(slotA.cellSize) * slotA.cellSize * 4u);

    // Release slotA and allocate a new tile at LOD0: must reuse slotA's freed slot index.
    ASSERT_TRUE(atlas.Release({{0, 0}, 0u}));
    EXPECT_FALSE(atlas.HasSlot({0, 0}, 0u));
    EXPECT_EQ(atlas.GetFreeSlotCount(0u), cap0 - 1u);

    ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(2, 0, 0u, 15.f)));
    TerrainAtlasSlot reused{};
    ASSERT_TRUE(atlas.GetSlot({2, 0}, 0u, reused));
    EXPECT_EQ(reused.slotIndex, slotA.slotIndex);
    EXPECT_EQ(reused.originX, slotA.originX);
    EXPECT_EQ(reused.originY, slotA.originY);

    // Verify GPU open-addressing hash table lookup matches HashTileLod.
    std::vector<Vector4> table;
    uint32_t             capacity = 0u;
    atlas.BuildGpuTileTable(table, capacity);
    ASSERT_GE(capacity, 256u);
    EXPECT_EQ(table.size(), static_cast<size_t>(capacity) * 3u);

    const uint32_t mask = capacity - 1u;
    const uint32_t h0   = TerrainAtlasManager::HashTileLod(2, 0, 0u, mask);
    bool           found = false;
    for (uint32_t probe = 0u; probe < 16u; ++probe) {
        const size_t base = static_cast<size_t>((h0 + probe) & mask) * 3u;
        if (table[base].w > 0.5f && static_cast<int32_t>(std::round(table[base].x)) == 2 &&
            static_cast<int32_t>(std::round(table[base].y)) == 0 && static_cast<uint32_t>(std::round(table[base].z)) == 0u) {
            EXPECT_FLOAT_EQ(table[base + 1u].x, static_cast<float>(reused.originX));
            EXPECT_FLOAT_EQ(table[base + 1u].y, static_cast<float>(reused.originY));
            EXPECT_FLOAT_EQ(table[base + 2u].x, 15.f);
            EXPECT_FLOAT_EQ(table[base + 2u].y, 20.f);
            found = true;
            break;
        }
    }
    EXPECT_TRUE(found);
}

TEST(TerrainAtlasManagerTest, CpuFallbackFrustumCullingExcludesBehindCameraAndUnloadedTiles)
{
    TerrainMeta meta;
    meta.tileSize   = 32u;
    meta.resolution = 1.f;
    meta.lodCount   = 2u;

    TerrainAtlasManager atlas;
    atlas.Configure(meta, 256u, 256u);

    TerrainRenderTileLodData frontTile;
    frontTile.coord      = {0, -1}; // z in [-32, 0] -> directly in front of camera looking -Z
    frontTile.lod        = 0u;
    frontTile.vertexSize = meta.GetLodVertexSize(0u);
    frontTile.minHeight  = 0.f;
    frontTile.maxHeight  = 10.f;
    frontTile.heights.assign(static_cast<size_t>(frontTile.vertexSize) * frontTile.vertexSize, 5.f);
    ASSERT_TRUE(atlas.AllocateOrUpdate(frontTile));

    TerrainRenderTileLodData behindTile = frontTile;
    behindTile.coord                    = {0, 3}; // z in [96, 128] -> far behind camera
    ASSERT_TRUE(atlas.AllocateOrUpdate(behindTile));

    const Vector3 eye(16.f, 25.f, 10.f);
    const Matrix4 view     = MakeLookAtView(eye, Vector3(16.f, 5.f, -20.f), Vector3(0.f, 1.f, 0.f));
    const Matrix4 proj     = MakePerspectiveProj(60.f * 3.14159265f / 180.f, 16.f / 9.f, 0.5f, 500.f);
    const auto    frustum  = ExtractTerrainFrustumPlanes(proj * view);
    const auto    blocks   = BuildTerrainClipmapBlocks(meta, eye, 2u, 16u);

    std::vector<GpuTerrainBlockInstance> visible;
    atlas.CullBlocksCpu(blocks, frustum, 6.f, visible);
    EXPECT_GT(visible.size(), 0u);
    EXPECT_LT(visible.size(), blocks.size());
    for (const auto &b : visible) {
        // Every surviving block must overlap frontTile (z <= 0), never behindTile (z >= 96).
        EXPECT_LT(b.b0.y, 64.f);
    }
}

TEST(TerrainRenderFeatureTest, PayloadRoundTripValidationAndSystemSinkIncrementalSync)
{
    const WorldPtr   world = World::CreateWorld();
    auto            *sys   = new TerrainSystem();
    world->AddSubSystem(Name(TerrainSystem::NAME.data()), sys);

    TerrainAssetData asset = MakeMultiLodTerrainAsset(16u, 1.f, 2u, 2u, 3u);
    ASSERT_TRUE(sys->Setup(asset));
    sys->SetStreamingEnabled(true);
    sys->SetStreamingFocus(Vector3(16.f, 0.f, 16.f));
    sys->SetStreamingRadii(128.f, 192.f);
    sys->SetLoadBudget(32u);

    TerrainRenderSource source({aurora::BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR, 1u});
    Interface<ITerrainRenderSink>::Get()->Register(source);

    for (int i = 0; i < 16; ++i) {
        world->Tick(0.016f);
        TaskExecutor::Get()->WaitForAll();
        world->Tick(0.016f);
        if (sys->GetPendingLoadCount() == 0u && sys->GetLoadedTileCount() >= 4u) {
            break;
        }
    }
    ASSERT_GE(sys->GetLoadedTileCount(), 4u);

    // Core CPU height query stays LOD0-independent regardless of render sink state.
    float h = 0.f;
    ASSERT_TRUE(sys->GetField().QueryHeight(Vector3(8.f, 0.f, 8.f), h));
    EXPECT_TRUE(std::isfinite(h));

    // Append into FramePacket -> emits RegisterSceneExtension + initial full terrain payload.
    aurora::FramePacket                   packet;
    aurora::SceneExtensionSourceView      view{world->GetRuntimeId(), {0u, 1u}, Vector3(16.f, 20.f, 16.f)};
    aurora::SceneExtensionSourceContext   ctx;
    ctx.scene                = {0u, 1u};
    ctx.hostEpoch            = 1u;
    ctx.renderer.deviceEpoch = 1u;
    ctx.views                = std::span(&view, 1u);
    ctx.shaders.sources      = std::make_shared<aurora::ShaderFileSystem>();

    ASSERT_FALSE(source.Append(packet, ctx).has_value());
    ASSERT_EQ(packet.featureCommands.size(), 1u);
    ASSERT_EQ(packet.extensions.size(), 1u);

    auto feature = source.GetFeature();
    ASSERT_NE(feature, nullptr);
    EXPECT_FALSE(feature->Validate(packet.extensions[0]).has_value());

    auto decoded = DecodeTerrainRenderPayload(packet.extensions[0]);
    ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(decoded));
    const auto *snap = std::get<const TerrainRenderSnapshot *>(decoded);
    ASSERT_NE(snap, nullptr);
    EXPECT_TRUE(packet.extensions[0].bytes.empty());
    EXPECT_TRUE(snap->resetAll);
    EXPECT_EQ(snap->addedOrUpdated.size(), sys->GetLoadedTileCount());

    // Steady-state second frame omits redundant heartbeat payload when viewport is already bound.
    aurora::FramePacket steadyPacket;
    ASSERT_FALSE(source.Append(steadyPacket, ctx).has_value());
    EXPECT_TRUE(steadyPacket.featureCommands.empty());
    EXPECT_TRUE(steadyPacket.extensions.empty());

    // Corrupted / trailing-bytes payload is cleanly rejected by Validate().
    aurora::FrameExtensionPayload bad = packet.extensions[0];
    bad.bytes.resize(8u);
    EXPECT_TRUE(feature->Validate(bad).has_value());
    aurora::FrameExtensionPayload legacyOnly = packet.extensions[0];
    legacyOnly.snapshot.reset();
    legacyOnly.bytes.resize(64u);
    EXPECT_TRUE(feature->Validate(legacyOnly).has_value());

    Interface<ITerrainRenderSink>::Get()->UnRegister();
}

TEST(TerrainAtlasManagerTest, LargeWorldBudgetedUploadAndChunkedSyncPreservePassBudget)
{
    // Verify 2km-scale tile bursts drain coarsest-LOD-first under per-frame upload caps and gate unuploaded slots.
    TerrainMeta meta;
    meta.tileSize   = 64u;
    meta.resolution = 1.f;
    meta.tileCountX = 32u; // 2048m x 2048m
    meta.tileCountY = 32u;
    meta.lodCount   = 6u;

    TerrainAtlasManager atlas;
    atlas.Configure(meta, 1024u, 1024u);
    EXPECT_GE(atlas.GetSlotCapacity(0u), 225u);
    EXPECT_GE(atlas.GetSlotCapacity(4u), 1024u);
    EXPECT_GE(atlas.GetSlotCapacity(5u), 1024u);

    auto makeTile = [&](int32_t tx, int32_t ty, uint32_t lod) {
        TerrainRenderTileLodData t;
        t.coord      = {tx, ty};
        t.lod        = lod;
        t.vertexSize = meta.GetLodVertexSize(lod);
        t.minHeight  = 0.f;
        t.maxHeight  = 120.f;
        t.heights.assign(static_cast<size_t>(t.vertexSize) * t.vertexSize, 42.f);
        return t;
    };

    for (int32_t i = 0; i < 40; ++i) {
        ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(i % 8, i / 8, 0u)));
        ASSERT_TRUE(atlas.AllocateOrUpdate(makeTile(i % 8, i / 8, 4u)));
    }
    EXPECT_EQ(atlas.GetPendingUploadCount(), 80u);

    // Before any uploads are consumed, onlyUploaded=true exposes 0 slots in the GPU table.
    std::vector<Vector4> table;
    uint32_t             cap = 0u;
    atlas.BuildGpuTileTable(table, cap, true);
    uint32_t validEntries = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (table[static_cast<size_t>(i) * 3u].w > 0.5f) {
            ++validEntries;
        }
    }
    EXPECT_EQ(validEntries, 0u);

    // First budgeted batch (32 tiles) must prioritize LOD4 (coarsest) over LOD0.
    const auto batch1 = atlas.ConsumePendingUploads(32u);
    ASSERT_EQ(batch1.size(), 32u);
    for (const auto &u : batch1) {
        EXPECT_EQ(u.lod, 4u);
    }
    EXPECT_EQ(atlas.GetPendingUploadCount(), 48u);

    atlas.BuildGpuTileTable(table, cap, true);
    validEntries = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (table[static_cast<size_t>(i) * 3u].w > 0.5f) {
            ++validEntries;
        }
    }
    EXPECT_EQ(validEntries, 32u);

    // Drain remaining batches until empty.
    const auto batch2 = atlas.ConsumePendingUploads(32u);
    const auto batch3 = atlas.ConsumePendingUploads(32u);
    EXPECT_EQ(batch2.size(), 32u);
    EXPECT_EQ(batch3.size(), 16u);
    EXPECT_FALSE(atlas.HasPendingUploads());

    // Verify TerrainRenderSource chunks a 160-tile initial sync across multiple packets under maxUploadsPerFrame=48.
    TerrainRenderSource source({11u, 1u});
    auto                snap = std::make_shared<TerrainRenderSnapshot>();
    snap->worldId            = Uuid::Create();
    snap->revision           = 1u;
    snap->resetAll           = true;
    snap->meta               = meta;
    snap->material.maxUploadsPerFrame = 48u;
    for (int32_t i = 0; i < 160; ++i) {
        snap->addedOrUpdated.push_back(makeTile(i % 16, i / 16, (i < 80) ? 0u : 5u));
    }
    source.Submit(snap);
    EXPECT_TRUE(source.HasPendingSync());

    aurora::SceneExtensionSourceView    view{snap->worldId, {0u, 1u}, Vector3(1024.f, 100.f, 1024.f)};
    aurora::SceneExtensionSourceContext ctx;
    ctx.scene                = {0u, 1u};
    ctx.hostEpoch            = 1u;
    ctx.renderer.deviceEpoch = 1u;
    ctx.views                = std::span(&view, 1u);
    ctx.shaders.sources      = std::make_shared<aurora::ShaderFileSystem>();

    uint32_t totalSent     = 0u;
    uint32_t syncFrames    = 0u;
    uint64_t prevRevision  = 0u;
    while (source.HasPendingSync() && syncFrames < 10u) {
        aurora::FramePacket pkt;
        ASSERT_FALSE(source.Append(pkt, ctx).has_value());
        ASSERT_EQ(pkt.extensions.size(), 1u);
        auto dec = DecodeTerrainRenderPayload(pkt.extensions[0]);
        ASSERT_TRUE(std::holds_alternative<const TerrainRenderSnapshot *>(dec));
        const auto *chunk = std::get<const TerrainRenderSnapshot *>(dec);
        ASSERT_NE(chunk, nullptr);
        EXPECT_GT(chunk->revision, prevRevision);
        prevRevision = chunk->revision;
        EXPECT_EQ(chunk->resetAll, syncFrames == 0u);
        EXPECT_LE(chunk->addedOrUpdated.size(), 48u);
        if (syncFrames == 0u) {
            EXPECT_EQ(chunk->addedOrUpdated.front().lod, 5u);
        }
        totalSent += static_cast<uint32_t>(chunk->addedOrUpdated.size());
        ++syncFrames;
    }
    EXPECT_FALSE(source.HasPendingSync());
    EXPECT_EQ(totalSent, 160u);
    EXPECT_EQ(syncFrames, 4u);
}
