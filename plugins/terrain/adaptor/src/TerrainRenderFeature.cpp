//
// Created on 2026/12/21.
//

#include <terrain/adaptor/TerrainRenderFeature.h>

#include "TerrainCullPass.h"
#include "TerrainPass.h"
#include <aurora/adaptor/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>
#include <type_traits>

namespace sky::terrain {
    namespace {
        constexpr uint32_t kTerrainPayloadMagic   = 0x54524E31u; // "TRN1"
        constexpr uint32_t kTerrainPayloadVersion = 1u;
        constexpr uint32_t kMaxPayloadTiles       = 16384u;
        constexpr uint32_t kMaxPacketTilesPerSync = 64u;
        constexpr size_t   kMaxPacketBytesPerSync = 4u * 1024u * 1024u;
        constexpr uint32_t kFlagResetAll          = 1u << 0u;
        constexpr aurora::SceneExtensionTypeId kTerrainViewStageSlotId =
            aurora::MakeSceneExtensionTypeId("sky::terrain::TerrainViewStageState");

        std::optional<aurora::RendererError> ValidateTerrainSnapshot(const TerrainRenderSnapshot &snapshot)
        {
            if (!snapshot.worldId) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires valid world"};
            }
            if (snapshot.meta.tileSize < 2u || !std::isfinite(snapshot.meta.resolution) || snapshot.meta.resolution <= 0.f) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload meta is invalid"};
            }
            if (snapshot.addedOrUpdated.size() > kMaxPayloadTiles || snapshot.removed.size() > kMaxPayloadTiles) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload exceeds tile budget"};
            }
            for (const auto &tile : snapshot.addedOrUpdated) {
                const size_t expectedHeights = static_cast<size_t>(tile.vertexSize) * tile.vertexSize;
                if (tile.vertexSize < 2u || tile.vertexSize > 1025u || tile.heights.size() < expectedHeights) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain tile height payload is incomplete"};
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

        static_assert(std::is_trivially_copyable_v<TerrainMeta>);
        static_assert(std::is_trivially_copyable_v<TerrainMaterialConfig>);
        static_assert(std::is_trivially_copyable_v<TerrainTileLodRef>);

        struct TerrainPayloadHeader {
            uint32_t              magic        = kTerrainPayloadMagic;
            uint32_t              version      = kTerrainPayloadVersion;
            Uuid                  worldId;
            uint64_t              revision     = 0u;
            uint32_t              flags        = 0u;
            uint32_t              addedCount   = 0u;
            uint32_t              removedCount = 0u;
            TerrainMeta           meta;
            TerrainMaterialConfig material;
        };
        static_assert(std::is_trivially_copyable_v<TerrainPayloadHeader>);

        struct TerrainTileWireHeader {
            int32_t  coordX     = 0;
            int32_t  coordY     = 0;
            uint32_t lod        = 0u;
            uint32_t vertexSize = 0u;
            float    minHeight  = 0.f;
            float    maxHeight  = 0.f;
            uint32_t splatBytes = 0u;
            uint32_t reserved   = 0u;
        };
        static_assert(std::is_trivially_copyable_v<TerrainTileWireHeader>);

        void AppendRawBytes(std::vector<uint8_t> &dst, const void *src, size_t count)
        {
            if (count == 0u) {
                return;
            }
            const size_t base = dst.size();
            dst.resize(base + count);
            std::memcpy(dst.data() + base, src, count);
        }

        template <typename T>
        bool ReadStruct(std::span<const uint8_t> bytes, size_t &offset, T &out)
        {
            if (offset + sizeof(T) > bytes.size()) {
                return false;
            }
            std::memcpy(&out, bytes.data() + offset, sizeof(T));
            offset += sizeof(T);
            return true;
        }

        std::variant<aurora::FrameError, aurora::ShaderPtr> CompileRasterProgram(aurora::FrameFeaturePrepareContext &context,
                                                                                 const aurora::ShaderResources      &files,
                                                                                 aurora::API                         backend,
                                                                                 const char                         *relPath,
                                                                                 const char                         *vsEntry,
                                                                                 const char                         *fsEntry)
        {
            aurora::ShaderTechnique tech;
            tech.vertex         = {.relativePath = relPath, .entry = vsEntry};
            tech.fragment       = {.relativePath = relPath, .entry = fsEntry};
            const auto compiled = aurora::CompileShaderTechnique(files, backend, tech);
            if (const auto *err = std::get_if<aurora::RendererError>(&compiled)) {
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, err->message};
            }
            return context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
        }

        std::variant<aurora::FrameError, aurora::ShaderPtr> CompileComputeProgram(aurora::FrameFeaturePrepareContext &context,
                                                                                  const aurora::ShaderResources      &files,
                                                                                  aurora::API                         backend,
                                                                                  const char                         *relPath,
                                                                                  const char                         *csEntry)
        {
            aurora::ShaderTechnique tech;
            tech.compute        = {.relativePath = relPath, .entry = csEntry};
            const auto compiled = aurora::CompileShaderTechnique(files, backend, tech);
            if (const auto *err = std::get_if<aurora::RendererError>(&compiled)) {
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, err->message};
            }
            return context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
        }

        uint64_t NextBufferCapacity(uint64_t needed, uint64_t minCap) noexcept
        {
            uint64_t cap = std::max(needed, minCap);
            cap          = (cap + 255u) & ~uint64_t{255u};
            return cap;
        }
    } // namespace

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeTerrainRenderPayload(const TerrainRenderSnapshot &snapshot, aurora::ViewportId output)
    {
        if (!snapshot.worldId || !output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires valid world and output"};
        }
        if (snapshot.meta.tileSize < 2u || !std::isfinite(snapshot.meta.resolution) || snapshot.meta.resolution <= 0.f) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload meta is invalid"};
        }
        if (snapshot.addedOrUpdated.size() > kMaxPayloadTiles || snapshot.removed.size() > kMaxPayloadTiles) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload exceeds tile budget"};
        }

        TerrainPayloadHeader header;
        header.worldId      = snapshot.worldId;
        header.revision     = snapshot.revision;
        header.flags        = snapshot.resetAll ? kFlagResetAll : 0u;
        header.addedCount   = static_cast<uint32_t>(snapshot.addedOrUpdated.size());
        header.removedCount = static_cast<uint32_t>(snapshot.removed.size());
        header.meta         = snapshot.meta;
        header.material     = snapshot.material;

        aurora::FrameExtensionPayload payload;
        payload.feature = Name("terrain");
        payload.outputs = {output};

        AppendRawBytes(payload.bytes, &header, sizeof(header));
        if (!snapshot.removed.empty()) {
            AppendRawBytes(payload.bytes, snapshot.removed.data(), snapshot.removed.size() * sizeof(TerrainTileLodRef));
        }
        for (const auto &tile : snapshot.addedOrUpdated) {
            const size_t expectedHeights = static_cast<size_t>(tile.vertexSize) * tile.vertexSize;
            if (tile.vertexSize < 2u || tile.heights.size() < expectedHeights) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain tile height payload is incomplete"};
            }
            TerrainTileWireHeader th;
            th.coordX     = tile.coord.x;
            th.coordY     = tile.coord.y;
            th.lod        = tile.lod;
            th.vertexSize = tile.vertexSize;
            th.minHeight  = tile.minHeight;
            th.maxHeight  = tile.maxHeight;
            th.splatBytes = static_cast<uint32_t>(tile.splatRgba.size());
            AppendRawBytes(payload.bytes, &th, sizeof(th));
            AppendRawBytes(payload.bytes, tile.heights.data(), expectedHeights * sizeof(float));
            if (!tile.splatRgba.empty()) {
                AppendRawBytes(payload.bytes, tile.splatRgba.data(), tile.splatRgba.size());
            }
        }
        return payload;
    }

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

    std::variant<aurora::RendererError, TerrainRenderSnapshot>
    DecodeTerrainRenderPayload(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("terrain")) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Unexpected terrain payload feature name"};
        }
        if (payload.outputs.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload requires an output"};
        }
        if (payload.snapshot) {
            if (!payload.bytes.empty()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain snapshot payload must not carry trailing wire bytes"};
            }
            const auto *typed = aurora::CastExtensionSnapshot<TerrainFrameSnapshot>(payload.snapshot);
            if (!typed) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain snapshot type mismatch"};
            }
            if (const auto err = ValidateTerrainSnapshot(typed->data)) {
                return *err;
            }
            return typed->data;
        }
        const std::span<const uint8_t> bytes(payload.bytes);
        size_t                         offset = 0u;
        TerrainPayloadHeader           header;
        if (!ReadStruct(bytes, offset, header)) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain payload header is truncated"};
        }
        if (header.magic != kTerrainPayloadMagic || header.version != kTerrainPayloadVersion || !header.worldId) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain payload header is invalid"};
        }
        if (header.meta.tileSize < 2u || !std::isfinite(header.meta.resolution) || header.meta.resolution <= 0.f ||
            header.addedCount > kMaxPayloadTiles || header.removedCount > kMaxPayloadTiles) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Terrain payload metadata out of bounds"};
        }

        TerrainRenderSnapshot out;
        out.worldId  = header.worldId;
        out.revision = header.revision;
        out.resetAll = (header.flags & kFlagResetAll) != 0u;
        out.meta     = header.meta;
        out.material = header.material;

        const size_t removedBytes = static_cast<size_t>(header.removedCount) * sizeof(TerrainTileLodRef);
        if (offset + removedBytes > bytes.size()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain removed tile list is truncated"};
        }
        out.removed.resize(header.removedCount);
        if (removedBytes > 0u) {
            std::memcpy(out.removed.data(), bytes.data() + offset, removedBytes);
            offset += removedBytes;
        }

        out.addedOrUpdated.reserve(header.addedCount);
        for (uint32_t i = 0u; i < header.addedCount; ++i) {
            TerrainTileWireHeader th;
            if (!ReadStruct(bytes, offset, th) || th.vertexSize < 2u || th.vertexSize > 1025u) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain tile header is invalid"};
            }
            const size_t vertCount   = static_cast<size_t>(th.vertexSize) * th.vertexSize;
            const size_t heightBytes = vertCount * sizeof(float);
            const size_t splatBytes  = th.splatBytes;
            if (offset + heightBytes > bytes.size() || offset + heightBytes + splatBytes > bytes.size()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain tile sample bytes are truncated"};
            }
            TerrainRenderTileLodData tile;
            tile.coord      = {th.coordX, th.coordY};
            tile.lod        = th.lod;
            tile.vertexSize = th.vertexSize;
            tile.minHeight  = th.minHeight;
            tile.maxHeight  = th.maxHeight;
            tile.heights.resize(vertCount);
            std::memcpy(tile.heights.data(), bytes.data() + offset, heightBytes);
            offset += heightBytes;
            if (splatBytes > 0u) {
                tile.splatRgba.resize(splatBytes);
                std::memcpy(tile.splatRgba.data(), bytes.data() + offset, splatBytes);
                offset += splatBytes;
            }
            out.addedOrUpdated.push_back(std::move(tile));
        }

        if (offset != bytes.size()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Terrain payload has trailing bytes"};
        }
        return out;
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

    std::optional<aurora::RendererError> TerrainRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        auto decoded = DecodeTerrainRenderPayload(payload);
        if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
            return *err;
        }
        return {};
    }

    void TerrainRenderFeature::ResetDeviceResources()
    {
        clipmapShader      = nullptr;
        depthShader        = nullptr;
        cullResetShader    = nullptr;
        cullBlocksShader   = nullptr;
        splatSampler       = nullptr;
        blockVertexBuffer  = nullptr;
        blockIndexBuffer   = nullptr;
        blockVertexBytes   = 0u;
        blockIndexBytes    = 0u;
        blockIndexCount    = 0u;
        cachedBlockQuads   = 0u;
        cachedBlockSkirts  = false;
        blockMeshDirty     = true;
        blockMeshCommitted = false;
        blockMeshPendingUploadSeq.reset();
        worlds.clear();
        shaderBackend = aurora::API::DEFAULT;
        shaderEpoch   = 0u;
    }

    aurora::FrameOperationResult TerrainRenderFeature::EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull)
    {
        const auto info       = context.GetRendererInfo();
        const bool sameDevice = (shaderBackend == info.backend && shaderEpoch == info.deviceEpoch);
        if (!sameDevice) {
            ResetDeviceResources();
            shaderBackend = info.backend;
            shaderEpoch   = info.deviceEpoch;
        }
        if (clipmapShader && depthShader && (!needGpuCull || (cullResetShader && cullBlocksShader))) {
            return aurora::FrameOperationComplete{};
        }
        if (files.mode == aurora::ShaderResourceMode::DEVELOPMENT && !files.sources) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain shader sources are unavailable"};
        }
        if (!clipmapShader) {
            auto compiled = CompileRasterProgram(context, files, info.backend, "terrain/TerrainClipmap.slang", "VSMain", "FSMain");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            clipmapShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        if (!depthShader) {
            auto compiled = CompileRasterProgram(context, files, info.backend, "terrain/TerrainClipmap.slang", "VSMain", "FSDepth");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            depthShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        if (needGpuCull && !cullResetShader) {
            auto compiled = CompileComputeProgram(context, files, info.backend, "terrain/TerrainCull.slang", "CSResetArgs");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            cullResetShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        if (needGpuCull && !cullBlocksShader) {
            auto compiled = CompileComputeProgram(context, files, info.backend, "terrain/TerrainCull.slang", "CSCullBlocks");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            cullBlocksShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult
    TerrainRenderFeature::EnsureBlockMeshBuffers(aurora::FrameFeaturePrepareContext &context, uint32_t blockQuads, bool enableSkirts)
    {
        const uint32_t quads = std::max(2u, (blockQuads + 1u) & ~1u);
        if (blockVertexBuffer && blockIndexBuffer && cachedBlockQuads == quads && cachedBlockSkirts == enableSkirts) {
            return aurora::FrameOperationComplete{};
        }

        const TerrainClipmapMesh mesh = BuildTerrainClipmapBlockMesh(quads, enableSkirts);
        cachedBlockVertices           = mesh.vertices;
        cachedBlockIndices            = mesh.indices;
        blockIndexCount               = static_cast<uint32_t>(cachedBlockIndices.size());
        blockVertexBytes              = static_cast<uint64_t>(cachedBlockVertices.size()) * sizeof(TerrainClipmapVertex);
        blockIndexBytes               = static_cast<uint64_t>(cachedBlockIndices.size()) * sizeof(uint32_t);

        aurora::Buffer::Descriptor vbDesc;
        vbDesc.size   = NextBufferCapacity(blockVertexBytes, 256u);
        vbDesc.memory = aurora::MemoryType::GPU_ONLY;
        vbDesc.usage  = aurora::BufferUsageFlagBit::VERTEX | aurora::BufferUsageFlagBit::TRANSFER_DST;
        auto vb       = context.CreatePersistentBuffer(vbDesc);
        if (const auto *err = std::get_if<aurora::FrameError>(&vb)) {
            return *err;
        }
        blockVertexBuffer = std::get<aurora::BufferPtr>(std::move(vb));

        aurora::Buffer::Descriptor ibDesc;
        ibDesc.size   = NextBufferCapacity(blockIndexBytes, 256u);
        ibDesc.memory = aurora::MemoryType::GPU_ONLY;
        ibDesc.usage  = aurora::BufferUsageFlagBit::INDEX | aurora::BufferUsageFlagBit::TRANSFER_DST;
        auto ib       = context.CreatePersistentBuffer(ibDesc);
        if (const auto *err = std::get_if<aurora::FrameError>(&ib)) {
            return *err;
        }
        blockIndexBuffer   = std::get<aurora::BufferPtr>(std::move(ib));
        cachedBlockQuads   = quads;
        cachedBlockSkirts  = enableSkirts;
        blockMeshDirty     = true;
        blockMeshCommitted = false;
        blockMeshPendingUploadSeq.reset();
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult TerrainRenderFeature::EnsureTileTableBuffer(aurora::FrameFeaturePrepareContext &context, WorldGpuState &world)
    {
        if (world.atlas.IsTileTableDirty() || world.cachedTileTable.empty()) {
            world.atlas.BuildGpuTileTable(world.cachedTileTable, world.tileTableCapacity, true);
            world.tileTableDirty = true;
            world.tileTablePendingUploadSeq.reset();
        }
        const uint64_t neededBytes = std::max<uint64_t>(256u, static_cast<uint64_t>(world.cachedTileTable.size()) * sizeof(Vector4));
        if (!world.tileTableBuffer || world.tileTableBufferBytes < neededBytes) {
            aurora::Buffer::Descriptor desc;
            desc.size   = NextBufferCapacity(neededBytes, 4096u);
            desc.memory = aurora::MemoryType::GPU_ONLY;
            desc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_DST;
            auto buf    = context.CreatePersistentBuffer(desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&buf)) {
                return *err;
            }
            world.tileTableBuffer      = std::get<aurora::BufferPtr>(std::move(buf));
            world.tileTableBufferBytes = desc.size;
            world.tileTableDirty       = true;
            world.tileTableCommitted   = false;
            world.tileTablePendingUploadSeq.reset();
        }
        return aurora::FrameOperationComplete{};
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
        stats.residentTileLods    = world.atlas.GetResidentCount();
    }

    aurora::FrameOperationResult TerrainRenderFeature::Prepare(aurora::FrameFeaturePrepareContext &context)
    {
        return OnPrepare(context);
    }

    aurora::FrameOperationResult TerrainRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        bool     anyTerrain   = false;
        bool     needGpuCull  = false;
        uint32_t desiredQuads = 16u;
        bool     desiredSkirt = true;

        std::vector<TerrainRenderSnapshot> decodedSnapshots;
        for (const auto &ext : context.GetInputs().prepared->extensions) {
            if (ext.feature != GetName()) {
                continue;
            }
            auto decoded = DecodeTerrainRenderPayload(ext);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            auto &snap = std::get<TerrainRenderSnapshot>(decoded);
            anyTerrain = true;
            if (snap.material.preferGpuDriven) {
                needGpuCull = true;
            }
            desiredQuads = snap.material.clipmapBlockQuads;
            desiredSkirt = snap.material.enableSkirts;
            decodedSnapshots.push_back(std::move(snap));
        }

        if (!anyTerrain) {
            return aurora::FrameOperationComplete{};
        }

        if (const auto res = EnsureShaders(context, needGpuCull); std::holds_alternative<aurora::FrameError>(res)) {
            return res;
        }
        if (const auto res = EnsureBlockMeshBuffers(context, desiredQuads, desiredSkirt); std::holds_alternative<aurora::FrameError>(res)) {
            return res;
        }

        for (const auto &snap : decodedSnapshots) {
            auto &world = worlds[snap.worldId];
            ApplySnapshot(world, snap);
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
            stats.pendingAtlasUploads = world.atlas.GetPendingUploadCount();
            if (const auto res = EnsureTileTableBuffer(context, world); std::holds_alternative<aurora::FrameError>(res)) {
                return res;
            }
        }
        return aurora::FrameOperationComplete{};
    }

    std::variant<aurora::FrameError, std::shared_ptr<TerrainRenderFeature::ViewStageState>>
    TerrainRenderFeature::BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                              const aurora::SceneStageViewContext &viewStage,
                                              const aurora::FrameExtensionPayload &payload)
    {
        if (!clipmapShader) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain shaders are unavailable"};
        }
        auto decoded = DecodeTerrainRenderPayload(payload);
        if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
        }
        const auto &snap = std::get<TerrainRenderSnapshot>(decoded);
        auto        it   = worlds.find(snap.worldId);
        if (it == worlds.end() || !blockVertexBuffer || !blockIndexBuffer) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain world state was not prepared"};
        }
        auto &world = it->second;
        if (world.atlas.GetResidentCount() == 0u) {
            return std::shared_ptr<ViewStageState>{};
        }

        const uint64_t frameSeq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;

        if (!splatSampler) {
            aurora::Sampler::Descriptor desc;
            desc.minFilter    = aurora::Filter::LINEAR;
            desc.magFilter    = aurora::Filter::LINEAR;
            desc.mipmapMode   = aurora::MipFilter::NEAREST;
            desc.addressModeU = desc.addressModeV = desc.addressModeW = aurora::WrapMode::CLAMP_TO_EDGE;
            auto created                                              = context.CreateSampler(desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                return *err;
            }
            splatSampler = std::get<aurora::SamplerPtr>(std::move(created));
        }

        // Idempotent buffer import keyed on frame-commit status (never flips mid-graph across views/stages).
        auto vbImp = context.ImportBuffer(blockVertexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, blockMeshCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&vbImp)) {
            return *err;
        }
        auto ibImp = context.ImportBuffer(blockIndexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, blockMeshCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&ibImp)) {
            return *err;
        }
        const auto blockVertexHandle = std::get<aurora::GraphBufferHandle>(vbImp);
        const auto blockIndexHandle  = std::get<aurora::GraphBufferHandle>(ibImp);

        if (blockMeshDirty && blockMeshPendingUploadSeq != frameSeq) {
            auto upVb = context.Upload(std::as_bytes(std::span{cachedBlockVertices}),
                                       aurora::BufferUsageFlagBit::VERTEX | aurora::BufferUsageFlagBit::TRANSFER_SRC);
            if (const auto *err = std::get_if<aurora::FrameError>(&upVb)) {
                return *err;
            }
            auto upIb = context.Upload(std::as_bytes(std::span{cachedBlockIndices}),
                                       aurora::BufferUsageFlagBit::INDEX | aurora::BufferUsageFlagBit::TRANSFER_SRC);
            if (const auto *err = std::get_if<aurora::FrameError>(&upIb)) {
                return *err;
            }
            const auto &vbRange = std::get<aurora::RasterBufferRange>(upVb);
            const auto &ibRange = std::get<aurora::RasterBufferRange>(upIb);
            if (const auto r = context.Copy(aurora::BufferCopyPass{vbRange.buffer, blockVertexHandle, vbRange.offset, 0u, vbRange.size, true,
                                                                   "terrain.upload.block_vb"});
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            if (const auto r = context.Copy(aurora::BufferCopyPass{ibRange.buffer, blockIndexHandle, ibRange.offset, 0u, ibRange.size, true,
                                                                   "terrain.upload.block_ib"});
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            blockMeshPendingUploadSeq = frameSeq;
        }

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
            auto hCreated     = context.CreatePersistentImage(hDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&hCreated)) {
                return *err;
            }
            world.heightAtlas = std::get<aurora::FramePersistentImage>(std::move(hCreated));

            aurora::Image::Descriptor sDesc = hDesc;
            sDesc.format                    = aurora::PixelFormat::RGBA8_UNORM;
            auto sCreated                   = context.CreatePersistentImage(sDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&sCreated)) {
                return *err;
            }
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

        auto ttImp = context.ImportBuffer(world.tileTableBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON,
                                          world.tileTableCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&ttImp)) {
            return *err;
        }
        const auto tileTableHandle = std::get<aurora::GraphBufferHandle>(ttImp);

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

        if (world.tileTableDirty && world.tileTablePendingUploadSeq != frameSeq) {
            auto upTT = context.Upload(std::as_bytes(std::span{world.cachedTileTable}),
                                       aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::TRANSFER_SRC);
            if (const auto *err = std::get_if<aurora::FrameError>(&upTT)) {
                return *err;
            }
            const auto &ttRange = std::get<aurora::RasterBufferRange>(upTT);
            if (const auto r = context.Copy(aurora::BufferCopyPass{ttRange.buffer, tileTableHandle, ttRange.offset, 0u, ttRange.size,
                                                                   true, "terrain.upload.tile_table"});
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            world.tileTablePendingUploadSeq = frameSeq;
        }

        const Matrix4 &viewProj   = viewStage.jitteredViewProjection;
        const Vector3  cameraPos  = viewStage.view.view.cameraPosition;
        auto           candidates = BuildTerrainClipmapBlocks(world.meta, cameraPos, world.material.clipmapLevels, cachedBlockQuads);
        stats.lastCandidateBlocks = static_cast<uint32_t>(candidates.size());
        if (candidates.empty()) {
            return std::shared_ptr<ViewStageState>{};
        }

        auto state                = std::make_shared<ViewStageState>();
        state->worldId            = snap.worldId;
        state->lodLayers          = lodLayers;
        state->tileTableBytes     = static_cast<uint64_t>(world.cachedTileTable.size()) * sizeof(Vector4);
        state->blockVertexHandle  = blockVertexHandle;
        state->blockIndexHandle   = blockIndexHandle;
        state->heightAtlasHandle  = hHandle;
        state->splatAtlasHandle   = sHandle;
        state->tileTableHandle    = tileTableHandle;

        const TerrainFrustumPlanes frustum    = ExtractTerrainFrustumPlanes(viewProj);
        const float                skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;
        const bool                 useGpuPath = world.material.preferGpuDriven && cullResetShader && cullBlocksShader;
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
            cullParams.cullParams    = {static_cast<float>(candidates.size()), static_cast<float>(cachedBlockQuads),
                                        static_cast<float>(blockIndexCount), static_cast<float>(world.tileTableCapacity)};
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
        if (auto *bb = aurora::BlackboardFromStageContext(viewStage)) {
            bb->SetSlot(kTerrainViewStageSlotId, state);
        }
        return state;
    }

    aurora::FrameOperationResult TerrainRenderFeature::BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                                        const aurora::SceneStageViewContext &viewStage)
    {
        const auto *bb = aurora::BlackboardFromStageContext(viewStage);
        if (!bb || bb->shadowAtlas.graph == 0 || bb->shadowCascadeCount == 0u || bb->shadowResolution == 0u || !depthShader) {
            return aurora::FrameOperationComplete{};
        }
        const auto state = bb->GetSlot<ViewStageState>(kTerrainViewStageSlotId);
        if (!state || state->candidates.empty()) {
            return aurora::FrameOperationComplete{};
        }
        const auto it = worlds.find(state->worldId);
        if (it == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto  &world      = it->second;
        const float  skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;
        const auto   arrayView  = aurora::RasterImageView{aurora::ImageViewType::VIEW_2D_ARRAY, 0u, 1u, 0u, state->lodLayers};
        const auto   shadowExt  = aurora::Extent2D{bb->shadowResolution, bb->shadowResolution};
        const uint32_t cascades = std::min<uint32_t>(bb->shadowCascadeCount, 4u);

        std::vector<GpuTerrainBlockInstance> cascadeVisible;
        for (uint32_t c = 0u; c < cascades; ++c) {
            const Matrix4       &cascadeVp      = bb->shadowCascadeProjections[c];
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
                                     static_cast<float>(cachedBlockQuads)};
            params.atlasParams    = {static_cast<float>(world.atlas.GetAtlasWidth()), static_cast<float>(world.atlas.GetAtlasHeight()),
                                     static_cast<float>(world.tileTableCapacity), world.material.enableGeomorph ? 1.f : 0.f};
            params.morphParams    = {world.material.geomorphStart, world.meta.heightScale, world.meta.heightOffset, 1.f};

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
                .range  = {state->blockVertexHandle, 0u, blockVertexBytes},
                .stride = sizeof(TerrainClipmapVertex),
                .rate   = aurora::VertexInputRate::PER_VERTEX,
            });
            draw.attributes.push_back(aurora::RasterVertexAttribute{0u, 0u, 0u, aurora::Format::F_RGB32, "POSITION", 0u});
            draw.indexed = aurora::RasterIndexedDraw{
                .range   = {state->blockIndexHandle, 0u, blockIndexBytes},
                .type    = aurora::IndexType::U32,
                .command = aurora::CmdDrawIndexed{blockIndexCount, static_cast<uint32_t>(cascadeVisible.size()), 0u, 0, 0u},
            };

            const aurora::PassResourceBindings *groups[] = {&bindings};
            if (const auto r = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::FrameRasterPass shadowPass;
            shadowPass.profileLabel = "terrain.shadow.csm";
            shadowPass.depth        = aurora::RasterDepthAttachment{
                .image    = bb->shadowAtlas,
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
        if (!viewStage.depth.graph || !clipmapShader) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain scene attachments or shaders are unavailable"};
        }
        const auto *bb = aurora::BlackboardFromStageContext(viewStage);
        if (!precomputed && bb) {
            precomputed = bb->GetSlot<ViewStageState>(kTerrainViewStageSlotId);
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

        const auto it = worlds.find(precomputed->worldId);
        if (it == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto   &world      = it->second;
        const Vector3 cameraPos  = viewStage.view.view.cameraPosition;
        const float   skirtDepth = world.material.enableSkirts ? std::max(0.f, world.material.skirtDepth) : 0.f;

        Vector3 sunDir(0.45f, 0.78f, 0.42f);
        Vector3 sunColor(1.0f, 0.96f, 0.88f);
        float   sunIntensity = 2.6f;
        float   ambientInt   = 0.45f;
        bool    hasDirLight  = false;
        for (const auto &light : viewStage.view.lights) {
            if (light.light.kind == aurora::RenderLightKind::DIRECTIONAL && light.light.intensity > 0.f) {
                sunDir       = -light.light.direction;
                sunColor     = light.light.color;
                sunIntensity = light.light.intensity;
                hasDirLight  = true;
                break;
            }
        }
        const auto &mediumOpt = bb ? bb->medium : std::optional<aurora::SceneHeightFog>{};
        const auto  fog       = mediumOpt.value_or(aurora::SceneHeightFog{});
        if (!hasDirLight && mediumOpt.has_value() && fog.volume.sunDirection.Length() > 1e-4f) {
            sunDir = fog.volume.sunDirection;
        }
        sunDir.Normalize();

        shared::TerrainPassParams params{};
        params.viewProjection = viewStage.jitteredViewProjection;
        params.cameraPosition = {cameraPos.x, cameraPos.y, cameraPos.z, skirtDepth};
        params.terrainOrigin  = {world.meta.origin.x, world.meta.origin.y, world.meta.origin.z, world.meta.GetTileWorldSize()};
        params.gridParams     = {world.meta.resolution, static_cast<float>(world.meta.tileSize), static_cast<float>(precomputed->lodLayers),
                                 static_cast<float>(cachedBlockQuads)};
        params.atlasParams    = {static_cast<float>(world.atlas.GetAtlasWidth()), static_cast<float>(world.atlas.GetAtlasHeight()),
                                 static_cast<float>(world.tileTableCapacity), world.material.enableGeomorph ? 1.f : 0.f};
        params.morphParams    = {world.material.geomorphStart, world.meta.heightScale, world.meta.heightOffset,
                                 viewStage.reverseDepth ? 1.f : 0.f};
        params.sunDirection   = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
        params.sunColor       = {sunColor.x, sunColor.y, sunColor.z, ambientInt};
        params.medium         = {fog.extinction, fog.baseHeight, fog.scaleHeight > 1e-4f ? (1.f / fog.scaleHeight) : 0.f, fog.maxDistance};
        params.mediumColor    = {fog.color.x, fog.color.y, fog.color.z, 1.f};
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
            .range  = {precomputed->blockVertexHandle, 0u, blockVertexBytes},
            .stride = sizeof(TerrainClipmapVertex),
            .rate   = aurora::VertexInputRate::PER_VERTEX,
        });
        draw.attributes.push_back(aurora::RasterVertexAttribute{0u, 0u, 0u, aurora::Format::F_RGB32, "POSITION", 0u});
        draw.indexed = aurora::RasterIndexedDraw{
            .range   = {precomputed->blockIndexHandle, 0u, blockIndexBytes},
            .type    = aurora::IndexType::U32,
            .command = precomputed->indirectDraw
                           ? aurora::CmdDrawIndexed{}
                           : aurora::CmdDrawIndexed{blockIndexCount, precomputed->directInstanceCount, 0u, 0, 0u},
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

    aurora::FrameOperationResult TerrainRenderFeature::Build(aurora::FrameGraphBuildContext        &context,
                                                             const aurora::SceneRenderStageContext &stage,
                                                             const aurora::FrameExtensionPayload   &payload)
    {
        const auto target = context.GetOutput(stage.view.view.output);
        if (!target) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Terrain scene target is unavailable"};
        }
        auto sceneToLogical = aurora::RenderIdentityMatrix();
        sceneToLogical.v[5] = -1.f;
        const Matrix4 viewProj = target->logicalToClip * sceneToLogical * stage.view.view.projection * stage.view.view.view;
        const aurora::SceneStageViewContext viewStage{
            .view                   = stage.view,
            .color                  = stage.color,
            .depth                  = stage.depth,
            .stableDepth            = stage.depth,
            .temporalResponse       = stage.temporalResponse,
            .extent                 = stage.extent,
            .jitteredViewProjection = viewProj,
            .stableViewProjection   = viewProj,
            .reverseDepth           = stage.view.view.depthMode == aurora::RenderDepthMode::REVERSE,
            .blackboard             = stage.blackboard,
        };
        auto pre = BuildPreViewCompute(context, viewStage, payload);
        if (const auto *err = std::get_if<aurora::FrameError>(&pre)) {
            return *err;
        }
        return BuildOpaqueStage(context, viewStage, payload, std::get<std::shared_ptr<ViewStageState>>(std::move(pre)));
    }

    void TerrainRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        if (blockMeshPendingUploadSeq && *blockMeshPendingUploadSeq <= sequence) {
            blockMeshDirty     = false;
            blockMeshCommitted = true;
            blockMeshPendingUploadSeq.reset();
        }
        for (auto &[id, world] : worlds) {
            if (world.atlasClearedSeq && *world.atlasClearedSeq <= sequence) {
                world.atlasClearedSeq.reset();
            }
            if (world.uploadsRecordedSeq && *world.uploadsRecordedSeq <= sequence) {
                world.frameUploads.clear();
                world.uploadsRecordedSeq.reset();
            }
            if (world.tileTablePendingUploadSeq && *world.tileTablePendingUploadSeq <= sequence) {
                world.tileTableDirty     = false;
                world.tileTableCommitted = true;
                world.tileTablePendingUploadSeq.reset();
            }
        }
    }

    void TerrainRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        if (blockMeshPendingUploadSeq && *blockMeshPendingUploadSeq == sequence) {
            blockMeshPendingUploadSeq.reset();
        }
        for (auto &[id, world] : worlds) {
            if (world.atlasClearedSeq && *world.atlasClearedSeq == sequence) {
                world.atlasClearedSeq.reset();
            }
            if (world.uploadsRecordedSeq && *world.uploadsRecordedSeq == sequence) {
                world.uploadsRecordedSeq.reset();
            }
            if (world.tileTablePendingUploadSeq && *world.tileTablePendingUploadSeq == sequence) {
                world.tileTablePendingUploadSeq.reset();
            }
        }
    }

    void TerrainRenderFeature::OnDeviceReset()
    {
        ResetDeviceResources();
    }

    void TerrainRenderFeature::OnRetired()
    {
        ResetDeviceResources();
    }

    // -------------------------------------------------------------------------
    // TerrainRenderSource
    // -------------------------------------------------------------------------

    void TerrainRenderSource::Submit(std::shared_ptr<const TerrainRenderSnapshot> snapshot)
    {
        if (!snapshot || !snapshot->worldId) {
            return;
        }
        auto &track    = worlds[snapshot->worldId];
        track.meta     = snapshot->meta;
        track.material = snapshot->material;
        track.latestRevision = std::max(track.latestRevision + 1u, snapshot->revision);

        if (snapshot->resetAll) {
            track.resident.clear();
            track.pendingAdded.clear();
            track.pendingRemoved.clear();
            track.needsFullSync = true;
        }
        for (const auto &rem : snapshot->removed) {
            const TileLodKey key{rem.coord, rem.lod};
            track.resident.erase(key);
            if (!track.needsFullSync) {
                track.pendingRemoved.push_back(rem);
            }
        }
        for (const auto &tile : snapshot->addedOrUpdated) {
            const TileLodKey key{tile.coord, tile.lod};
            track.resident[key] = tile;
            if (!track.needsFullSync) {
                track.pendingAdded.push_back(key);
            }
        }
    }

    void TerrainRenderSource::RemoveWorld(const Uuid &worldId)
    {
        worlds.erase(worldId);
    }

    void TerrainRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid()) {
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        }
        registeredScene = {};
        hostEpoch       = 0u;
        deviceEpoch     = 0u;
    }

    bool TerrainRenderSource::HasPendingSync() const
    {
        for (const auto &[worldId, track] : worlds) {
            if (track.needsFullSync || !track.pendingAdded.empty() || !track.pendingRemoved.empty() || track.sentRevision < track.latestRevision) {
                return true;
            }
        }
        return false;
    }

    std::optional<aurora::RendererError>
    TerrainRenderSource::Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch || !context.renderer.deviceEpoch) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Terrain source requires an active renderer"};
        }
        if (context.shaders.mode == aurora::ShaderResourceMode::DEVELOPMENT && !context.shaders.sources) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Terrain host shader resources are unavailable"};
        }

        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch || deviceEpoch != context.renderer.deviceEpoch;
        auto       candidate  = newSession ? std::make_shared<TerrainRenderFeature>(context.shaders) : feature;

        std::vector<aurora::FrameExtensionPayload> additions;
        struct WorldCommitState {
            bool   clearFullSync = false;
            size_t addedConsumed = 0u;
            bool   clearRemoved  = false;
            bool   advanceRev    = false;
        };
        std::unordered_map<Uuid, WorldCommitState> commitStates;

        for (const auto &view : context.views) {
            if (!view.world || !view.output.IsValid()) {
                continue;
            }
            const auto it = worlds.find(view.world);
            if (it == worlds.end() || it->second.resident.empty()) {
                continue;
            }
            auto &track = it->second;

            TerrainRenderSnapshot delta;
            delta.worldId  = view.world;
            delta.meta     = track.meta;
            delta.material = track.material;

            const bool firstViewForWorld = !commitStates.contains(view.world);
            auto      &commit            = commitStates[view.world];

            const uint32_t tileBudget = std::clamp(
                track.material.maxUploadsPerFrame > 0u ? track.material.maxUploadsPerFrame : kMaxPacketTilesPerSync, 1u, 256u);

            if (firstViewForWorld && (newSession || track.needsFullSync)) {
                // Rebuild pendingAdded from all resident tiles sorted coarsest LOD first, then drain one budgeted chunk.
                track.pendingAdded.clear();
                track.pendingAdded.reserve(track.resident.size());
                for (const auto &[key, data] : track.resident) {
                    track.pendingAdded.push_back(key);
                }
                std::stable_sort(track.pendingAdded.begin(), track.pendingAdded.end(),
                                 [](const TileLodKey &a, const TileLodKey &b) { return a.lod > b.lod; });
                track.pendingRemoved.clear();

                delta.resetAll        = true;
                commit.clearFullSync  = true;
                commit.advanceRev     = true;
                size_t estimatedBytes = sizeof(TerrainPayloadHeader);
                for (const auto &key : track.pendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t tileBytes =
                        sizeof(TerrainTileWireHeader) + found->second.heights.size() * sizeof(float) + found->second.splatRgba.size();
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= tileBudget || estimatedBytes + tileBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += tileBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else if (firstViewForWorld &&
                       (track.sentRevision < track.latestRevision || !track.pendingAdded.empty() || !track.pendingRemoved.empty())) {
                delta.resetAll      = false;
                delta.removed       = track.pendingRemoved;
                commit.clearRemoved = true;
                commit.advanceRev   = true;
                if (track.pendingAdded.size() > tileBudget) {
                    std::stable_sort(track.pendingAdded.begin(), track.pendingAdded.end(),
                                     [](const TileLodKey &a, const TileLodKey &b) { return a.lod > b.lod; });
                }
                size_t estimatedBytes = sizeof(TerrainPayloadHeader) + delta.removed.size() * sizeof(TerrainTileLodRef);
                for (const auto &key : track.pendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t tileBytes =
                        sizeof(TerrainTileWireHeader) + found->second.heights.size() * sizeof(float) + found->second.splatRgba.size();
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= tileBudget || estimatedBytes + tileBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += tileBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else {
                // Steady-state frame (or 2nd view in same frame): metadata-only heartbeat, zero tile upload.
                delta.revision = track.emittedRevision;
                delta.resetAll = false;
            }

            auto encoded = EncodeTerrainRenderSnapshot(std::move(delta), view.output);
            if (const auto *err = std::get_if<aurora::RendererError>(&encoded)) {
                return *err;
            }
            additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
        }

        if (newSession && !additions.empty()) {
            packet.featureCommands.push_back(aurora::RegisterSceneExtension{id, context.scene, candidate});
            feature         = std::move(candidate);
            shaders         = context.shaders;
            registeredScene = context.scene;
            hostEpoch       = context.hostEpoch;
            deviceEpoch     = context.renderer.deviceEpoch;
        }
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.begin()), std::make_move_iterator(additions.end()));

        for (const auto &[worldId, commit] : commitStates) {
            auto &track = worlds[worldId];
            if (commit.advanceRev) {
                ++track.emittedRevision;
            }
            if (commit.clearFullSync) {
                track.needsFullSync = false;
            }
            if (commit.clearRemoved) {
                track.pendingRemoved.clear();
            }
            if (commit.addedConsumed > 0u) {
                const size_t n = std::min(commit.addedConsumed, track.pendingAdded.size());
                track.pendingAdded.erase(track.pendingAdded.begin(), track.pendingAdded.begin() + static_cast<ptrdiff_t>(n));
            }
            if (track.pendingAdded.empty() && track.pendingRemoved.empty() && !track.needsFullSync) {
                track.sentRevision = track.latestRevision;
            }
        }
        return {};
    }

} // namespace sky::terrain
