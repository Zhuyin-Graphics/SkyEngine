//
// Created on 2026/12/21.
//

#include <terrain/adaptor/TerrainRenderFeature.h>

#include "TerrainCullPass.h"
#include "TerrainPass.h"
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <span>

namespace sky::terrain {
    namespace {
        constexpr uint32_t kMaxPayloadTiles = 16384u;
        constexpr aurora::SceneExtensionTypeId kTerrainViewStageSlotId =
            aurora::MakeSceneExtensionTypeId("sky::terrain::TerrainViewStageState");

        bool IsFiniteVec3(const Vector3 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        bool IsFiniteVec4(const Vector4 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        std::optional<aurora::RendererError> ValidateTerrainSnapshot(const TerrainRenderSnapshot &snapshot)
        {
            if (!snapshot.worldId) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires valid world"};
            }
            if (snapshot.meta.tileSize < 2u || !std::isfinite(snapshot.meta.resolution) || snapshot.meta.resolution <= 0.f ||
                !std::isfinite(snapshot.meta.heightScale) || !std::isfinite(snapshot.meta.heightOffset) || !IsFiniteVec3(snapshot.meta.origin)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload meta is invalid"};
            }
            if (!std::isfinite(snapshot.material.skirtDepth) || !std::isfinite(snapshot.material.geomorphStart)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload material parameters must be finite"};
            }
            for (const auto &c : snapshot.material.layerColors) {
                if (!IsFiniteVec4(c)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload layer color must be finite"};
                }
            }
            if (snapshot.addedOrUpdated.size() > kMaxPayloadTiles || snapshot.removed.size() > kMaxPayloadTiles) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload exceeds tile budget"};
            }
            for (const auto &tile : snapshot.addedOrUpdated) {
                const size_t expectedHeights = static_cast<size_t>(tile.vertexSize) * tile.vertexSize;
                if (tile.vertexSize < 2u || tile.vertexSize > 1025u || tile.heights.size() < expectedHeights) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain tile height payload is incomplete"};
                }
                if (!std::isfinite(tile.minHeight) || !std::isfinite(tile.maxHeight) || tile.minHeight > tile.maxHeight) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain tile height bounds must be finite and ordered"};
                }
                for (const float h : tile.heights) {
                    if (!std::isfinite(h)) {
                        return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain tile contains non-finite height sample"};
                    }
                }
            }
            return {};
        }

        uint32_t ResolveAtlasDimension(const TerrainMeta &meta, const TerrainMaterialConfig &material) noexcept
        {
            uint32_t dim = material.atlasSize > 0u ? material.atlasSize : TerrainAtlasManager::kDefaultAtlasSize;
            if (meta.GetLodVertexSize(0u) > 65u) {
                dim = std::max(dim, 2048u);
            }
            return std::clamp(dim, 512u, 4096u);
        }

        uint64_t NextBufferCapacity(uint64_t needed, uint64_t minCap) noexcept
        {
            uint64_t cap = std::max(needed, minCap);
            cap          = (cap + 255u) & ~uint64_t{255u};
            return cap;
        }
    } // namespace

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainRenderSnapshot(TerrainRenderSnapshot snapshot, aurora::ViewportId output)
    {
        if (!output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires valid output"};
        }
        if (const auto err = ValidateTerrainSnapshot(snapshot)) {
            return *err;
        }
        auto holder  = std::make_shared<TerrainFrameSnapshot>();
        holder->data = std::move(snapshot);
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("terrain");
        payload.outputs  = {output};
        payload.snapshot = std::move(holder);
        return payload;
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainViewportUnbind(aurora::ViewportId output)
    {
        if (!output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain unbind payload requires valid output"};
        }
        auto holder            = std::make_shared<TerrainFrameSnapshot>();
        holder->unbindViewport = true;
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("terrain");
        payload.outputs  = {output};
        payload.snapshot = std::move(holder);
        return payload;
    }

    std::variant<aurora::RendererError, const TerrainRenderSnapshot *>
    DecodeTerrainRenderPayload(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("terrain")) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Unexpected terrain payload feature name"};
        }
        if (payload.outputs.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires an output"};
        }
        for (const auto &out : payload.outputs) {
            if (!out.IsValid()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload contains an invalid output"};
            }
        }
        if (!payload.snapshot) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain payload requires a typed snapshot"};
        }
        if (!payload.bytes.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain snapshot payload must not carry trailing wire bytes"};
        }
        const auto *typed = aurora::CastExtensionSnapshot<TerrainFrameSnapshot>(payload.snapshot);
        if (!typed) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain snapshot type mismatch"};
        }
        if (typed->unbindViewport) {
            if (typed->data.worldId || !typed->data.addedOrUpdated.empty() || !typed->data.removed.empty()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain unbind payload must carry empty world data"};
            }
            return &typed->data;
        }
        if (const auto err = ValidateTerrainSnapshot(typed->data)) {
            return *err;
        }
        return &typed->data;
    }

    struct TerrainRenderFeature::ViewStageState {
        Uuid                                      worldId;
        uint32_t                                  lodLayers          = 0u;
        uint64_t                                  tileTableBytes     = 0u;
        aurora::GraphBufferHandle                 blockVertexHandle{};
        aurora::GraphBufferHandle                 blockIndexHandle{};
        aurora::GraphImageHandle                  heightAtlasHandle{};
        aurora::GraphImageHandle                  splatAtlasHandle{};
        aurora::GraphBufferHandle                 tileTableHandle{};
        aurora::RasterBufferRange                 visibleBlocksRange{};
        std::optional<aurora::RasterIndirectDraw> indirectDraw;
        uint32_t                                  directInstanceCount = 0u;
        bool                                      useGpuPath          = false;
        bool                                      hasDrawableBlocks   = false;
        std::vector<GpuTerrainBlockInstance>      candidates;
    };

    TerrainRenderFeature::TerrainRenderFeature(aurora::ShaderResources resources) : files(std::move(resources)) {}

    TerrainRenderFeature::~TerrainRenderFeature() = default;

    bool TerrainRenderFeature::WantsBuildWithoutPayload(aurora::ViewportId output) const noexcept
    {
        const auto worldId = viewportTracker.FindWorld(output);
        if (!worldId) {
            return false;
        }
        const auto wIt = worlds.find(*worldId);
        return wIt != worlds.end() && wIt->second.atlas.GetResidentCount() > 0u;
    }

    std::optional<aurora::RendererError> TerrainRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        auto decoded = DecodeTerrainRenderPayload(payload);
        if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
            return *err;
        }
        return {};
    }

    aurora::FrameOperationResult TerrainRenderFeature::EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull)
    {
        aurora::ShaderTechnique clipmapTech{};
        clipmapTech.vertex   = {.relativePath = "terrain/TerrainClipmap.slang", .entry = "VSMain"};
        clipmapTech.fragment = {.relativePath = "terrain/TerrainClipmap.slang", .entry = "FSMain"};
        aurora::ShaderTechnique depthTech{};
        depthTech.vertex   = {.relativePath = "terrain/TerrainClipmap.slang", .entry = "VSMain"};
        depthTech.fragment = {.relativePath = "terrain/TerrainClipmap.slang", .entry = "FSDepth"};

        if (needGpuCull) {
            aurora::ShaderTechnique cullResetTech{};
            cullResetTech.compute = {.relativePath = "terrain/TerrainCull.slang", .entry = "CSResetArgs"};
            aurora::ShaderTechnique cullBlocksTech{};
            cullBlocksTech.compute = {.relativePath = "terrain/TerrainCull.slang", .entry = "CSCullBlocks"};
            const std::array<aurora::ShaderBatchEntry, 4> batch = {{
                {clipmapTech, &clipmapShader, true},
                {depthTech, &depthShader, true},
                {cullResetTech, &cullResetShader, true},
                {cullBlocksTech, &cullBlocksShader, true},
            }};
            return aurora::PrepareShaderBatch(context, files, batch);
        }
        const std::array<aurora::ShaderBatchEntry, 2> batch = {{
            {clipmapTech, &clipmapShader, true},
            {depthTech, &depthShader, true},
        }};
        return aurora::PrepareShaderBatch(context, files, batch);
    }

    void TerrainRenderFeature::ResetWorldBuffers(WorldGpuState &world)
    {
        world.tileTableBuffer.Reset();
        world.tileTableCapacity = 0u;
        world.cachedTileTable.clear();
        world.blockVertexBuffer.Reset();
        world.blockIndexBuffer.Reset();
        world.blockIndexCount   = 0u;
        world.cachedBlockQuads  = 0u;
        world.cachedBlockSkirts = false;
        world.cachedBlockVertices.clear();
        world.cachedBlockIndices.clear();
    }

    void TerrainRenderFeature::PrepareBlockMeshData(WorldGpuState &world)
    {
        const uint32_t quads        = std::max(2u, (world.material.clipmapBlockQuads + 1u) & ~1u);
        const bool     enableSkirts = world.material.enableSkirts;
        if (!world.cachedBlockVertices.empty() && !world.cachedBlockIndices.empty() && world.cachedBlockQuads == quads &&
            world.cachedBlockSkirts == enableSkirts) {
            return;
        }
        TerrainClipmapMesh mesh   = BuildTerrainClipmapBlockMesh(quads, enableSkirts);
        world.cachedBlockVertices = std::move(mesh.vertices);
        world.cachedBlockIndices  = std::move(mesh.indices);
        world.blockIndexCount     = static_cast<uint32_t>(world.cachedBlockIndices.size());
        world.cachedBlockQuads    = quads;
        world.cachedBlockSkirts   = enableSkirts;
        world.blockVertexBuffer.MarkDirty();
        world.blockIndexBuffer.MarkDirty();
    }

    void TerrainRenderFeature::PrepareTileTableData(WorldGpuState &world)
    {
        if (world.atlas.IsTileTableDirty() || world.cachedTileTable.empty()) {
            world.atlas.BuildGpuTileTable(world.cachedTileTable, world.tileTableCapacity, true);
            world.tileTableBuffer.MarkDirty();
        }
    }

    void TerrainRenderFeature::ApplySnapshot(WorldGpuState &world, const TerrainRenderSnapshot &snapshot)
    {
        if (snapshot.revision <= world.lastAppliedRevision && !snapshot.resetAll) {
            return;
        }
        const uint32_t targetLayers = std::clamp(snapshot.meta.lodCount > 0u ? snapshot.meta.lodCount : 1u, 1u, TerrainAtlasManager::kMaxLodLayers);
        const uint32_t targetDim    = ResolveAtlasDimension(snapshot.meta, snapshot.material);
        const bool     metaChanged  = world.atlasLayers != targetLayers || world.atlasDim != targetDim || world.meta.tileSize != snapshot.meta.tileSize;
        world.meta                  = snapshot.meta;
        world.material              = snapshot.material;

        if (snapshot.resetAll || metaChanged || world.lastAppliedRevision == 0u) {
            world.atlas.Configure(snapshot.meta, targetDim, targetDim);
            world.frameUploads.clear();
            world.uploadsRecordedSeq.reset();
            if (metaChanged) {
                world.heightAtlas    = {};
                world.splatAtlas     = {};
                world.atlasLayers    = targetLayers;
                world.atlasDim       = targetDim;
                world.atlasAllocated = false;
                world.atlasClearedSeq.reset();
            }
        }
        for (const auto &rem : snapshot.removed) {
            world.atlas.Release(rem);
        }
        for (const auto &tile : snapshot.addedOrUpdated) {
            world.atlas.AllocateOrUpdate(tile);
        }
        world.lastAppliedRevision = snapshot.revision;
        if (world.atlas.GetResidentCount() == 0u) {
            world.frameUploads.clear();
            world.uploadsRecordedSeq.reset();
            world.heightAtlas    = {};
            world.splatAtlas     = {};
            world.atlasAllocated = false;
            world.atlasClearedSeq.reset();
            ResetWorldBuffers(world);
        }
        uint32_t totalResident = 0u;
        for (const auto &[id, w] : worlds) {
            totalResident += w.atlas.GetResidentCount();
        }
        stats.residentTileLods = totalResident;
    }

    aurora::FrameOperationResult TerrainRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        bool anyTerrain  = false;
        bool needGpuCull = false;

        struct DecodedExt {
            const TerrainRenderSnapshot           *snap    = nullptr;
            const std::vector<aurora::ViewportId> *outputs = nullptr;
        };
        std::vector<DecodedExt>         decodedSnapshots;
        std::vector<aurora::ViewportId> unbindOutputs;
        for (const auto &ext : context.GetInputs().prepared->extensions) {
            if (ext.feature != GetName()) {
                continue;
            }
            auto decoded = DecodeTerrainRenderPayload(ext);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            const auto *snap = std::get<const TerrainRenderSnapshot *>(decoded);
            if (!snap->worldId) {
                for (const auto &out : ext.outputs) {
                    if (out.IsValid()) {
                        unbindOutputs.push_back(out);
                    }
                }
                continue;
            }
            anyTerrain = true;
            if (snap->material.preferGpuDriven) {
                needGpuCull = true;
            }
            decodedSnapshots.push_back({snap, &ext.outputs});
        }

        viewportTracker.SyncPreparedViews(context.GetInputs().prepared->views, unbindOutputs, [&](const Uuid &worldId) {
            const auto wIt = worlds.find(worldId);
            return wIt != worlds.end() && wIt->second.atlas.GetResidentCount() > 0u;
        });

        bool hasResidentWorld = false;
        for (const auto &[wid, w] : worlds) {
            if (w.atlas.GetResidentCount() > 0u || w.atlas.GetPendingUploadCount() > 0u || !w.frameUploads.empty()) {
                hasResidentWorld = true;
                if (w.material.preferGpuDriven) {
                    needGpuCull = true;
                }
            }
        }
        if (!anyTerrain && !hasResidentWorld) {
            stats.residentTileLods    = 0u;
            stats.pendingAtlasUploads = 0u;
            return aurora::FrameOperationComplete{};
        }

        if (const auto res = EnsureShaders(context, needGpuCull); std::holds_alternative<aurora::FrameError>(res)) {
            return res;
        }

        for (const auto &entry : decodedSnapshots) {
            auto &world = worlds[entry.snap->worldId];
            ApplySnapshot(world, *entry.snap);
            if (world.atlas.GetResidentCount() > 0u) {
                for (const auto &out : *entry.outputs) {
                    viewportTracker.BindViewport(out, entry.snap->worldId);
                }
            } else {
                viewportTracker.UnbindWorld(entry.snap->worldId);
                ResetWorldBuffers(world);
                worlds.erase(entry.snap->worldId);
            }
        }

        uint32_t totalResident = 0u;
        uint32_t totalPending  = 0u;
        for (auto &[wid, world] : worlds) {
            const uint32_t resident = world.atlas.GetResidentCount();
            totalResident += resident;
            if (resident == 0u) {
                ResetWorldBuffers(world);
                continue;
            }
            PrepareBlockMeshData(world);
            // Drain at most maxUploadsPerFrame tiles in Prepare so tileTable only exposes slots uploaded on or before this frame.
            const uint32_t budget    = std::clamp(world.material.maxUploadsPerFrame > 0u ? world.material.maxUploadsPerFrame : 64u, 1u, 256u);
            const uint32_t remaining = budget > world.frameUploads.size() ? budget - static_cast<uint32_t>(world.frameUploads.size()) : 0u;
            if (remaining > 0u) {
                auto batch = world.atlas.ConsumePendingUploads(remaining);
                if (!batch.empty()) {
                    world.frameUploads.insert(world.frameUploads.end(), std::make_move_iterator(batch.begin()),
                                              std::make_move_iterator(batch.end()));
                    world.uploadsRecordedSeq.reset();
                }
            }
            totalPending += world.atlas.GetPendingUploadCount();
            PrepareTileTableData(world);
        }
        stats.residentTileLods    = totalResident;
        stats.pendingAtlasUploads = totalPending;
        return aurora::FrameOperationComplete{};
    }

    std::variant<aurora::FrameError, std::shared_ptr<TerrainRenderFeature::ViewStageState>>
    TerrainRenderFeature::BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                              const aurora::SceneStageViewContext &viewStage,
                                              const aurora::FrameExtensionPayload &payload)
    {
        viewportTracker.ObserveView(viewStage.view.id, viewStage.view.view.output, viewStage.view.view.scene);
        Uuid worldId;
        if (payload.snapshot || !payload.bytes.empty()) {
            auto decoded = DecodeTerrainRenderPayload(payload);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            const auto *snap = std::get<const TerrainRenderSnapshot *>(decoded);
            if (!snap->worldId) {
                return std::shared_ptr<ViewStageState>{};
            }
            worldId = snap->worldId;
            const auto wCheck = worlds.find(worldId);
            if (wCheck != worlds.end() && wCheck->second.atlas.GetResidentCount() > 0u) {
                viewportTracker.BindViewport(viewStage.view.view.output, worldId);
            }
        } else {
            const auto boundWorld = viewportTracker.FindWorld(viewStage.view.view.output);
            if (!boundWorld) {
                return std::shared_ptr<ViewStageState>{};
            }
            worldId = *boundWorld;
        }
        auto it = worlds.find(worldId);
        if (it == worlds.end()) {
            return std::shared_ptr<ViewStageState>{};
        }
        auto &world = it->second;
        if (world.atlas.GetResidentCount() == 0u) {
            return std::shared_ptr<ViewStageState>{};
        }
        if (!clipmapShader.IsValid()) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain shaders are unavailable"};
        }
        if (world.cachedBlockVertices.empty() || world.cachedBlockIndices.empty() || world.cachedTileTable.empty()) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain world state was not prepared"};
        }

        const uint64_t frameSeq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;

        if (!splatSampler.IsValid()) {
            aurora::Sampler::Descriptor desc;
            desc.minFilter    = aurora::Filter::LINEAR;
            desc.magFilter    = aurora::Filter::LINEAR;
            desc.mipmapMode   = aurora::MipFilter::NEAREST;
            desc.addressModeU = desc.addressModeV = desc.addressModeW = aurora::WrapMode::CLAMP_TO_EDGE;
            auto created                                              = context.CreateSampler(desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                return *err;
            }
            splatSampler = std::get<aurora::SamplerHandle>(created);
        }

        aurora::StagedPersistentBuffer::UploadDesc vbDesc{};
        vbDesc.usage       = aurora::BufferUsageFlagBit::VERTEX;
        vbDesc.finalState  = aurora::CopyBufferState::COMMON;
        vbDesc.minCapacity = 256u;
        vbDesc.debugName   = "terrain.block_vb";
        vbDesc.copyLabel   = "terrain.upload.block_vb";
        auto vbUploaded    = world.blockVertexBuffer.EnsureUploaded(context, std::as_bytes(std::span{world.cachedBlockVertices}), vbDesc);
        if (const auto *err = std::get_if<aurora::FrameError>(&vbUploaded)) {
            return *err;
        }
        const auto blockVertexHandle = std::get<aurora::GraphBufferHandle>(vbUploaded);

        aurora::StagedPersistentBuffer::UploadDesc ibDesc{};
        ibDesc.usage       = aurora::BufferUsageFlagBit::INDEX;
        ibDesc.finalState  = aurora::CopyBufferState::COMMON;
        ibDesc.minCapacity = 256u;
        ibDesc.debugName   = "terrain.block_ib";
        ibDesc.copyLabel   = "terrain.upload.block_ib";
        auto ibUploaded    = world.blockIndexBuffer.EnsureUploaded(context, std::as_bytes(std::span{world.cachedBlockIndices}), ibDesc);
        if (const auto *err = std::get_if<aurora::FrameError>(&ibUploaded)) {
            return *err;
        }
        const auto blockIndexHandle = std::get<aurora::GraphBufferHandle>(ibUploaded);

        const uint32_t lodLayers = world.atlas.GetLodCount();
        if (!world.atlasAllocated || world.atlasLayers != lodLayers) {
            world.heightAtlas    = {};
            world.splatAtlas     = {};
            world.atlasAllocated = false;
            world.atlasClearedSeq.reset();

            aurora::Image::Descriptor hDesc;
            hDesc.imageType   = aurora::ImageType::IMAGE_2D;
            hDesc.format      = aurora::PixelFormat::R32_SFLOAT;
            hDesc.extent      = {world.atlas.GetAtlasWidth(), world.atlas.GetAtlasHeight(), 1u};
            hDesc.mipLevels   = 1u;
            hDesc.arrayLayers = lodLayers;
            hDesc.usage       = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST | aurora::ImageUsageFlagBit::RENDER_TARGET;
            hDesc.memory      = aurora::MemoryType::GPU_ONLY;
            auto hCreated = context.CreatePersistentImage(hDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&hCreated)) {
                return *err;
            }
            auto nextHeightAtlas = std::get<aurora::FramePersistentImage>(std::move(hCreated));

            aurora::Image::Descriptor sDesc = hDesc;
            sDesc.format                    = aurora::PixelFormat::RGBA8_UNORM;
            auto sCreated                   = context.CreatePersistentImage(sDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&sCreated)) {
                return *err;
            }
            world.heightAtlas    = std::move(nextHeightAtlas);
            world.splatAtlas     = std::get<aurora::FramePersistentImage>(std::move(sCreated));
            world.atlasLayers    = lodLayers;
            world.atlasAllocated = true;
        }

        auto hImp = context.ImportPersistentImage(world.heightAtlas, aurora::ImageLayout::SHADER_READ_ONLY);
        if (const auto *err = std::get_if<aurora::FrameError>(&hImp)) {
            return *err;
        }
        auto sImp = context.ImportPersistentImage(world.splatAtlas, aurora::ImageLayout::SHADER_READ_ONLY);
        if (const auto *err = std::get_if<aurora::FrameError>(&sImp)) {
            return *err;
        }
        const auto &hImported  = std::get<aurora::FrameImportedImage>(hImp);
        const auto &sImported  = std::get<aurora::FrameImportedImage>(sImp);
        const auto  hHandle    = hImported.image;
        const auto  sHandle    = sImported.image;

        bool hWritten = false;
        bool sWritten = false;
        if ((!hImported.initialized || !sImported.initialized) && world.atlasClearedSeq != frameSeq) {
            if (!hImported.initialized) {
                aurora::ClearImagePass clearH;
                clearH.image        = hHandle;
                clearH.range        = {0u, 1u, 0u, lodLayers, aurora::AspectFlagBit::COLOR_BIT};
                clearH.color        = {world.meta.heightOffset, 0.f, 0.f, 0.f};
                clearH.profileLabel = "terrain.atlas.clear_height";
                if (const auto r = context.ClearImage(std::move(clearH)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                hWritten = true;
            }
            if (!sImported.initialized) {
                aurora::ClearImagePass clearS;
                clearS.image        = sHandle;
                clearS.range        = {0u, 1u, 0u, lodLayers, aurora::AspectFlagBit::COLOR_BIT};
                clearS.color        = {1.f, 0.f, 0.f, 0.f};
                clearS.profileLabel = "terrain.atlas.clear_splat";
                if (const auto r = context.ClearImage(std::move(clearS)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                sWritten = true;
            }
            world.atlasClearedSeq = frameSeq;
        }

        if (!world.frameUploads.empty() && world.uploadsRecordedSeq != frameSeq) {
            stats.maxUploadsSingleFrame = std::max(stats.maxUploadsSingleFrame, static_cast<uint32_t>(world.frameUploads.size()));
            for (const auto &u : world.frameUploads) {
                auto upH = context.Upload(std::as_bytes(std::span{u.heights}),
                                          aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_SRC, 16u);
                if (const auto *err = std::get_if<aurora::FrameError>(&upH)) {
                    return *err;
                }
                const auto &hRange = std::get<aurora::RasterBufferRange>(upH);
                aurora::BufferImageCopy hRegion;
                hRegion.bufferOffset = hRange.offset;
                hRegion.subRange     = {0u, u.lod, 1u, aurora::AspectFlagBit::COLOR_BIT};
                hRegion.imageOffset  = {static_cast<int32_t>(u.originX), static_cast<int32_t>(u.originY), 0};
                hRegion.imageExtent  = {u.cellSize, u.cellSize, 1u};
                if (const auto r = context.Copy(aurora::BufferImageCopyPass{hRange.buffer, hHandle, hRegion,
                                                                            aurora::ImageCopyDirection::BUFFER_TO_IMAGE, true, "terrain.atlas.upload_h"});
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }

                auto upS = context.Upload(std::as_bytes(std::span{u.splatRgba}),
                                          aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_SRC, 16u);
                if (const auto *err = std::get_if<aurora::FrameError>(&upS)) {
                    return *err;
                }
                const auto &sRange = std::get<aurora::RasterBufferRange>(upS);
                aurora::BufferImageCopy sRegion = hRegion;
                sRegion.bufferOffset            = sRange.offset;
                if (const auto r = context.Copy(aurora::BufferImageCopyPass{sRange.buffer, sHandle, sRegion,
                                                                            aurora::ImageCopyDirection::BUFFER_TO_IMAGE, true, "terrain.atlas.upload_s"});
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                hWritten = true;
                sWritten = true;
                ++stats.atlasUploads;
            }
            world.uploadsRecordedSeq = frameSeq;
        }
        // Export modified persistent atlases so FrameGraph DCE never drops clears/uploads when terrain is offscreen.
        if (hWritten) {
            if (const auto r = context.Export(hHandle); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
        }
        if (sWritten) {
            if (const auto r = context.Export(sHandle); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
        }

        const uint64_t                             ttBytes = static_cast<uint64_t>(world.cachedTileTable.size()) * sizeof(Vector4);
        aurora::StagedPersistentBuffer::UploadDesc ttDesc{};
        ttDesc.usage       = aurora::BufferUsageFlagBit::STORAGE;
        ttDesc.finalState  = aurora::CopyBufferState::COMMON;
        ttDesc.minCapacity = (world.tileTableBuffer.Capacity() < ttBytes)
                                 ? std::max<uint64_t>(4096u, world.tileTableBuffer.Capacity() + (world.tileTableBuffer.Capacity() / 2u))
                                 : 4096u;
        ttDesc.debugName   = "terrain.tile_table";
        ttDesc.copyLabel   = "terrain.upload.tile_table";
        auto ttUploaded    = world.tileTableBuffer.EnsureUploaded(context, std::as_bytes(std::span{world.cachedTileTable}), ttDesc);
        if (const auto *err = std::get_if<aurora::FrameError>(&ttUploaded)) {
            return *err;
        }
        const auto tileTableHandle = std::get<aurora::GraphBufferHandle>(ttUploaded);

        const Matrix4 &viewProj   = viewStage.jitteredViewProjection;
        const Vector3  cameraPos  = viewStage.view.view.cameraPosition;
        auto           candidates = BuildTerrainClipmapBlocks(world.meta, cameraPos, world.material.clipmapLevels, world.cachedBlockQuads);
        stats.lastCandidateBlocks = static_cast<uint32_t>(candidates.size());
        if (candidates.empty()) {
            return std::shared_ptr<ViewStageState>{};
        }

        auto state                = std::make_shared<ViewStageState>();
        state->worldId            = worldId;
        state->lodLayers          = lodLayers;
        state->tileTableBytes     = world.tileTableBuffer.ValidBytes();
        state->blockVertexHandle  = blockVertexHandle;
        state->blockIndexHandle   = blockIndexHandle;
        state->heightAtlasHandle  = hHandle;
        state->splatAtlasHandle   = sHandle;
        state->tileTableHandle    = tileTableHandle;

        const TerrainFrustumPlanes frustum    = ExtractTerrainFrustumPlanes(viewProj);
        const float                skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;
        const bool                 useGpuPath = world.material.preferGpuDriven && cullResetShader.IsValid() && cullBlocksShader.IsValid();
        state->useGpuPath                     = useGpuPath;

        if (useGpuPath) {
            const uint64_t candBytes = static_cast<uint64_t>(candidates.size()) * sizeof(GpuTerrainBlockInstance);
            auto           upCand    = context.Upload(std::as_bytes(std::span{candidates}), aurora::BufferUsageFlagBit::STORAGE);
            if (const auto *err = std::get_if<aurora::FrameError>(&upCand)) {
                return *err;
            }
            const auto &candRange = std::get<aurora::RasterBufferRange>(upCand);

            aurora::Buffer::Descriptor visDesc;
            visDesc.size   = NextBufferCapacity(candBytes, 256u);
            visDesc.memory = aurora::MemoryType::GPU_ONLY;
            visDesc.usage  = aurora::BufferUsageFlagBit::STORAGE;
            auto visBuf    = context.CreateBuffer(visDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&visBuf)) {
                return *err;
            }
            const auto visHandle = std::get<aurora::GraphBufferHandle>(visBuf);

            aurora::Buffer::Descriptor indDesc;
            indDesc.size   = 64u;
            indDesc.memory = aurora::MemoryType::GPU_ONLY;
            indDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::INDIRECT;
            auto indBuf    = context.CreateBuffer(indDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&indBuf)) {
                return *err;
            }
            const auto indHandle = std::get<aurora::GraphBufferHandle>(indBuf);

            shared::TerrainCullParams cullParams{};
            for (uint32_t i = 0u; i < 6u; ++i) {
                cullParams.frustumPlanes[i] = frustum.planes[i];
            }
            cullParams.terrainOrigin = {world.meta.origin.x, world.meta.origin.y, world.meta.origin.z, world.meta.GetTileWorldSize()};
            cullParams.cullParams    = {static_cast<float>(candidates.size()), static_cast<float>(world.cachedBlockQuads),
                                        static_cast<float>(world.blockIndexCount), static_cast<float>(world.tileTableCapacity)};
            cullParams.lodParams     = {static_cast<float>(lodLayers), skirtDepth, 0.f, 0.f};

            auto upCull = context.WriteUniform(shared::TerrainCullPassBindings::gCull.set, shared::TerrainCullPassBindings::gCull.binding,
                                               std::as_bytes(std::span{&cullParams, 1}));
            if (const auto *err = std::get_if<aurora::FrameError>(&upCull)) {
                return *err;
            }
            const auto &cullUbo = std::get<aurora::RasterUniformBinding>(upCull);

            {
                aurora::FrameComputePass    resetPass;
                aurora::ComputeBindingDraft draft;
                resetPass.shader       = cullResetShader;
                resetPass.profileLabel = "terrain.gpu.reset_args";
                resetPass.dispatch     = aurora::CmdDispatch{1u, 1u, 1u};
                draft.buffers.push_back({shared::TerrainCullPassBindings::gCull.set, shared::TerrainCullPassBindings::gCull.binding, cullUbo.range,
                                         cullUbo.dynamicOffset, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::TerrainCullPassBindings::gIndirectArgs.set, shared::TerrainCullPassBindings::gIndirectArgs.binding,
                                         {indHandle, 0u, 20u}, 0u, aurora::FrameAccessMode::WRITE});
                if (const auto r = aurora::SetComputeBindings(resetPass, std::move(draft)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = context.Compute(std::move(resetPass)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
            }

            {
                aurora::FrameComputePass    cullPass;
                aurora::ComputeBindingDraft draft;
                cullPass.shader       = cullBlocksShader;
                cullPass.profileLabel = "terrain.gpu.cull_blocks";
                cullPass.dispatch     = aurora::CmdDispatch{(static_cast<uint32_t>(candidates.size()) + 63u) / 64u, 1u, 1u};
                draft.buffers.push_back({shared::TerrainCullPassBindings::gCull.set, shared::TerrainCullPassBindings::gCull.binding, cullUbo.range,
                                         cullUbo.dynamicOffset, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::TerrainCullPassBindings::gCandidateBlocks.set, shared::TerrainCullPassBindings::gCandidateBlocks.binding,
                                         candRange, 0u, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::TerrainCullPassBindings::gTileTable.set, shared::TerrainCullPassBindings::gTileTable.binding,
                                         {tileTableHandle, 0u, state->tileTableBytes}, 0u, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::TerrainCullPassBindings::gVisibleBlocks.set, shared::TerrainCullPassBindings::gVisibleBlocks.binding,
                                         {visHandle, 0u, visDesc.size}, 0u, aurora::FrameAccessMode::WRITE});
                draft.buffers.push_back({shared::TerrainCullPassBindings::gIndirectArgs.set, shared::TerrainCullPassBindings::gIndirectArgs.binding,
                                         {indHandle, 0u, 20u}, 0u, aurora::FrameAccessMode::READ_WRITE});
                if (const auto r = aurora::SetComputeBindings(cullPass, std::move(draft)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = context.Compute(std::move(cullPass)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
            }

            state->visibleBlocksRange = {visHandle, 0u, visDesc.size};
            state->indirectDraw       = aurora::RasterIndirectDraw{{indHandle, 0u, 20u}, 1u, 0u};
            state->hasDrawableBlocks  = true;
            ++stats.gpuDrivenFrames;
        } else {
            std::vector<GpuTerrainBlockInstance> visible;
            world.atlas.CullBlocksCpu(candidates, frustum, skirtDepth, visible, true);
            stats.lastCpuVisibleBlocks = static_cast<uint32_t>(visible.size());
            ++stats.cpuFallbackFrames;
            if (!visible.empty()) {
                auto upVis = context.Upload(std::as_bytes(std::span{visible}), aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *err = std::get_if<aurora::FrameError>(&upVis)) {
                    return *err;
                }
                state->visibleBlocksRange  = std::get<aurora::RasterBufferRange>(upVis);
                state->directInstanceCount = static_cast<uint32_t>(visible.size());
                state->hasDrawableBlocks   = true;
            }
        }

        state->candidates = std::move(candidates);
        viewStage.SetSlot(kTerrainViewStageSlotId, state);
        return state;
    }

    aurora::FrameOperationResult TerrainRenderFeature::BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                                        const aurora::SceneStageViewContext &viewStage)
    {
        if (viewStage.shadow.atlas.graph == 0 || viewStage.shadow.cascadeCount == 0u || viewStage.shadow.resolution == 0u ||
            !depthShader.IsValid()) {
            return aurora::FrameOperationComplete{};
        }
        const auto state = viewStage.GetSlot<ViewStageState>(kTerrainViewStageSlotId);
        if (!state || state->candidates.empty()) {
            return aurora::FrameOperationComplete{};
        }
        const auto it = worlds.find(state->worldId);
        if (it == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto    &world      = it->second;
        const float    skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;
        const auto     arrayView  = aurora::RasterImageView{aurora::ImageViewType::VIEW_2D_ARRAY, 0u, 1u, 0u, state->lodLayers};
        const auto     shadowExt  = aurora::Extent2D{viewStage.shadow.resolution, viewStage.shadow.resolution};
        const uint32_t cascades   = std::min<uint32_t>(viewStage.shadow.cascadeCount, static_cast<uint32_t>(viewStage.shadow.cascadeProjections.size()));

        std::vector<GpuTerrainBlockInstance> cascadeVisible;
        for (uint32_t c = 0u; c < cascades; ++c) {
            const Matrix4       &cascadeVp      = viewStage.shadow.cascadeProjections[c];
            TerrainFrustumPlanes cascadeFrustum = ExtractTerrainFrustumPlanes(cascadeVp);
            // Omit near plane so upstream hills outside the camera slice still cast shadows (vertex shader pancakes z >= 0).
            cascadeFrustum.planes[4]            = Vector4(0.f, 0.f, 0.f, 1.f);
            cascadeVisible.clear();
            world.atlas.CullBlocksCpu(state->candidates, cascadeFrustum, skirtDepth, cascadeVisible, true);
            if (cascadeVisible.empty()) {
                continue;
            }
            auto upVis = context.Upload(std::as_bytes(std::span{cascadeVisible}), aurora::BufferUsageFlagBit::STORAGE);
            if (const auto *err = std::get_if<aurora::FrameError>(&upVis)) {
                return *err;
            }
            const auto &visRange = std::get<aurora::RasterBufferRange>(upVis);

            shared::TerrainPassParams params{};
            params.viewProjection = cascadeVp;
            params.cameraPosition = {viewStage.view.view.cameraPosition.x, viewStage.view.view.cameraPosition.y,
                                     viewStage.view.view.cameraPosition.z, skirtDepth};
            params.terrainOrigin  = {world.meta.origin.x, world.meta.origin.y, world.meta.origin.z, world.meta.GetTileWorldSize()};
            params.gridParams     = {world.meta.resolution, static_cast<float>(world.meta.tileSize), static_cast<float>(state->lodLayers),
                                     static_cast<float>(world.cachedBlockQuads)};
            params.atlasParams    = {static_cast<float>(world.atlas.GetAtlasWidth()), static_cast<float>(world.atlas.GetAtlasHeight()),
                                     static_cast<float>(world.tileTableCapacity), world.material.enableGeomorph ? 1.f : 0.f};
            params.morphParams    = {world.material.geomorphStart, world.meta.heightScale, world.meta.heightOffset, 1.f};
            params.exposure       = {1.f, 1.f, 0.f, 0.f};

            aurora::PassResourceBindings bindings(shared::GetTerrainClipmapPassReflection());
            if (const auto r = bindings.UniformData(shared::TerrainClipmapPassBindings::gTerrain, params);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Image(shared::TerrainClipmapPassBindings::gHeightAtlas, state->heightAtlasHandle, arrayView, true);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Image(shared::TerrainClipmapPassBindings::gSplatAtlas, state->splatAtlasHandle, arrayView);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Sampler(shared::TerrainClipmapPassBindings::gSplatSampler, splatSampler);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Storage(shared::TerrainClipmapPassBindings::gVisibleBlocks, visRange);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Storage(shared::TerrainClipmapPassBindings::gTileTable,
                                                aurora::RasterBufferRange{state->tileTableHandle, 0u, state->tileTableBytes});
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::RasterDraw draw;
            draw.shader   = depthShader;
            draw.scissor  = {{0, 0}, shadowExt};
            draw.cullMode = aurora::CullModeFlagBits::NONE;
            draw.depth    = {true, true, aurora::CompareOp::LESS_OR_EQUAL};
            draw.vertices.push_back(aurora::RasterVertexStream{
                .range  = {state->blockVertexHandle, 0u, world.blockVertexBuffer.ValidBytes()},
                .stride = sizeof(TerrainClipmapVertex),
                .rate   = aurora::VertexInputRate::PER_VERTEX,
            });
            draw.attributes.push_back(aurora::RasterVertexAttribute{0u, 0u, 0u, aurora::Format::F_RGB32, "POSITION", 0u});
            draw.indexed = aurora::RasterIndexedDraw{
                .range   = {state->blockIndexHandle, 0u, world.blockIndexBuffer.ValidBytes()},
                .type    = aurora::IndexType::U32,
                .command = aurora::CmdDrawIndexed{world.blockIndexCount, static_cast<uint32_t>(cascadeVisible.size()), 0u, 0, 0u},
            };

            const aurora::PassResourceBindings *groups[] = {&bindings};
            if (const auto r = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::FrameRasterPass shadowPass;
            shadowPass.profileLabel = "terrain.shadow.csm";
            shadowPass.depth        = aurora::RasterDepthAttachment{
                .image    = viewStage.shadow.atlas,
                .load     = aurora::LoadOp::LOAD,
                .store    = aurora::StoreOp::STORE,
                .clear    = 1.f,
                .view     = {.mip = 0u, .layer = c},
                .readOnly = false,
            };
            shadowPass.draws.push_back(std::move(draw));
            if (const auto r = context.Raster(std::move(shadowPass)); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult TerrainRenderFeature::BuildOpaqueStage(aurora::FrameGraphBuildContext        &context,
                                                                        const aurora::SceneStageViewContext   &viewStage,
                                                                        const aurora::FrameExtensionPayload   &payload,
                                                                        std::shared_ptr<const ViewStageState>  precomputed)
    {
        if (!precomputed) {
            precomputed = viewStage.GetSlot<ViewStageState>(kTerrainViewStageSlotId);
        }
        if (!precomputed) {
            auto computed = BuildPreViewCompute(context, viewStage, payload);
            if (const auto *err = std::get_if<aurora::FrameError>(&computed)) {
                return *err;
            }
            precomputed = std::get<std::shared_ptr<ViewStageState>>(std::move(computed));
        }
        if (!precomputed || !precomputed->hasDrawableBlocks) {
            return aurora::FrameOperationComplete{};
        }
        if (!viewStage.depth.graph || !clipmapShader.IsValid()) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain scene attachments or shaders are unavailable"};
        }

        const auto it = worlds.find(precomputed->worldId);
        if (it == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto   &world      = it->second;
        const Vector3 cameraPos  = viewStage.view.view.cameraPosition;
        const float   skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;

        const aurora::SceneHeightFog fog =
            viewStage.medium.medium != nullptr ? *viewStage.medium.medium : aurora::SceneHeightFog{};
        const bool suppressInlineFog = viewStage.sceneMediumPassActive;
        const aurora::ScenePrimaryDirectionalLight primaryLight =
            viewStage.primaryLight.valid ? viewStage.primaryLight
                                         : aurora::ResolvePrimaryDirectionalLight(viewStage.view, viewStage.medium.medium);
        Vector3 sunDir(0.45f, 0.78f, 0.42f);
        Vector3 sunColor(1.0f, 0.96f, 0.88f);
        float   sunIntensity = 2.6f;
        float   ambientInt   = 0.45f;
        if (primaryLight.valid) {
            sunDir = primaryLight.directionToLight;
            if (primaryLight.intensity > 0.f) {
                sunColor     = primaryLight.color;
                sunIntensity = primaryLight.intensity;
            }
        }
        sunDir.Normalize();

        shared::TerrainPassParams params{};
        params.viewProjection = viewStage.jitteredViewProjection;
        params.cameraPosition = {cameraPos.x, cameraPos.y, cameraPos.z, skirtDepth};
        params.terrainOrigin  = {world.meta.origin.x, world.meta.origin.y, world.meta.origin.z, world.meta.GetTileWorldSize()};
        params.gridParams     = {world.meta.resolution, static_cast<float>(world.meta.tileSize), static_cast<float>(precomputed->lodLayers),
                                 static_cast<float>(world.cachedBlockQuads)};
        params.atlasParams    = {static_cast<float>(world.atlas.GetAtlasWidth()), static_cast<float>(world.atlas.GetAtlasHeight()),
                                 static_cast<float>(world.tileTableCapacity), world.material.enableGeomorph ? 1.f : 0.f};
        params.morphParams    = {world.material.geomorphStart, world.meta.heightScale, world.meta.heightOffset,
                                 viewStage.reverseDepth ? 1.f : 0.f};
        params.sunDirection   = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
        params.sunColor       = {sunColor.x, sunColor.y, sunColor.z, ambientInt};
        params.medium         = {suppressInlineFog ? 0.f : fog.extinction, fog.baseHeight, fog.scaleHeight > 1e-4f ? (1.f / fog.scaleHeight) : 0.f,
                                 fog.maxDistance};
        params.mediumColor    = {fog.color.x, fog.color.y, fog.color.z, 1.f};
        params.exposure       = {viewStage.preExposure, viewStage.invPreExposure, 0.f, 0.f};
        for (uint32_t i = 0u; i < 4u; ++i) {
            params.layerColors[i] = world.material.layerColors[i];
        }

        const aurora::RasterImageView arrayView{aurora::ImageViewType::VIEW_2D_ARRAY, 0u, 1u, 0u, precomputed->lodLayers};
        aurora::PassResourceBindings  bindings(shared::GetTerrainClipmapPassReflection());
        if (const auto r = bindings.UniformData(shared::TerrainClipmapPassBindings::gTerrain, params);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = bindings.Image(shared::TerrainClipmapPassBindings::gHeightAtlas, precomputed->heightAtlasHandle, arrayView, true);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = bindings.Image(shared::TerrainClipmapPassBindings::gSplatAtlas, precomputed->splatAtlasHandle, arrayView);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = bindings.Sampler(shared::TerrainClipmapPassBindings::gSplatSampler, splatSampler);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = bindings.Storage(shared::TerrainClipmapPassBindings::gVisibleBlocks, precomputed->visibleBlocksRange);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = bindings.Storage(shared::TerrainClipmapPassBindings::gTileTable,
                                            aurora::RasterBufferRange{precomputed->tileTableHandle, 0u, precomputed->tileTableBytes});
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }

        aurora::RasterDraw draw;
        draw.shader   = clipmapShader;
        draw.scissor  = {{0, 0}, viewStage.extent};
        draw.cullMode = aurora::CullModeFlagBits::NONE;
        draw.depth    = {true, true, viewStage.reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL};
        draw.vertices.push_back(aurora::RasterVertexStream{
            .range  = {precomputed->blockVertexHandle, 0u, world.blockVertexBuffer.ValidBytes()},
            .stride = sizeof(TerrainClipmapVertex),
            .rate   = aurora::VertexInputRate::PER_VERTEX,
        });
        draw.attributes.push_back(aurora::RasterVertexAttribute{0u, 0u, 0u, aurora::Format::F_RGB32, "POSITION", 0u});
        draw.indexed = aurora::RasterIndexedDraw{
            .range   = {precomputed->blockIndexHandle, 0u, world.blockIndexBuffer.ValidBytes()},
            .type    = aurora::IndexType::U32,
            .command = precomputed->indirectDraw
                           ? aurora::CmdDrawIndexed{}
                           : aurora::CmdDrawIndexed{world.blockIndexCount, precomputed->directInstanceCount, 0u, 0, 0u},
        };
        if (precomputed->indirectDraw) {
            draw.indirect = *precomputed->indirectDraw;
        }

        const aurora::PassResourceBindings *groups[] = {&bindings};
        if (const auto r = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }

        aurora::FrameRasterPass rasterPass;
        rasterPass.profileLabel = precomputed->useGpuPath ? "terrain.clipmap.gpu" : "terrain.clipmap.cpu";
        rasterPass.color        = viewStage.color;
        rasterPass.load         = aurora::LoadOp::LOAD;
        rasterPass.store        = aurora::StoreOp::STORE;
        rasterPass.depth        = aurora::RasterDepthAttachment{
            .image    = viewStage.depth,
            .load     = aurora::LoadOp::LOAD,
            .store    = aurora::StoreOp::STORE,
            .clear    = viewStage.reverseDepth ? 0.f : 1.f,
            .readOnly = false,
        };
        rasterPass.draws.push_back(std::move(draw));
        return context.Raster(std::move(rasterPass));
    }

    aurora::FrameOperationResult TerrainRenderFeature::OnBuildStage(aurora::RenderStage                  stage,
                                                                    aurora::FrameGraphBuildContext      &context,
                                                                    const aurora::SceneStageViewContext &viewStage,
                                                                    const aurora::FrameExtensionPayload &payload)
    {
        if (stage == aurora::RenderStage::PRE_VIEW_COMPUTE) {
            auto pre = BuildPreViewCompute(context, viewStage, payload);
            if (const auto *err = std::get_if<aurora::FrameError>(&pre)) {
                return *err;
            }
            return aurora::FrameOperationComplete{};
        }
        if (stage == aurora::RenderStage::SHADOW) {
            return BuildShadowStage(context, viewStage);
        }
        if (stage == aurora::RenderStage::OPAQUE) {
            return BuildOpaqueStage(context, viewStage, payload, nullptr);
        }
        return aurora::FrameOperationComplete{};
    }

    void TerrainRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        for (auto &[id, world] : worlds) {
            world.blockVertexBuffer.OnFrameCommitted(sequence);
            world.blockIndexBuffer.OnFrameCommitted(sequence);
            world.tileTableBuffer.OnFrameCommitted(sequence);
            if (world.atlasClearedSeq && *world.atlasClearedSeq <= sequence) {
                world.atlasClearedSeq.reset();
            }
            if (world.uploadsRecordedSeq && *world.uploadsRecordedSeq <= sequence) {
                world.frameUploads.clear();
                world.uploadsRecordedSeq.reset();
            }
        }
    }

    void TerrainRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        for (auto &[id, world] : worlds) {
            world.blockVertexBuffer.OnFrameDiscarded(sequence);
            world.blockIndexBuffer.OnFrameDiscarded(sequence);
            world.tileTableBuffer.OnFrameDiscarded(sequence);
            if (world.atlasClearedSeq && *world.atlasClearedSeq == sequence) {
                world.atlasClearedSeq.reset();
            }
            if (world.uploadsRecordedSeq && *world.uploadsRecordedSeq == sequence) {
                world.uploadsRecordedSeq.reset();
            }
        }
    }

    void TerrainRenderFeature::OnViewDestroyed(aurora::ViewId view)
    {
        viewportTracker.OnViewDestroyed(view);
    }

    void TerrainRenderFeature::OnSceneDestroyed(aurora::SceneId scene)
    {
        viewportTracker.OnSceneDestroyed(scene);
    }

    void TerrainRenderFeature::OnRetired()
    {
        clipmapShader    = {};
        depthShader      = {};
        cullResetShader  = {};
        cullBlocksShader = {};
        splatSampler     = {};
        worlds.clear();
        viewportTracker.Reset();
        stats = {};
    }

} // namespace sky::terrain
