//
// Created on 2026/12/22.
//

#include <vegetation/adaptor/VegetationRenderFeature.h>

#include "VegetationCullPass.h"
#include "VegetationPass.h"
#include <aurora/adaptor/renderer/SceneExtensionRetirementQueue.h>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>
#include <type_traits>

static const char *TAG = "VegetationRender";

namespace sky::vegetation {
    namespace {
        constexpr uint32_t kVegPayloadMagic       = 0x56454731u; // "VEG1"
        constexpr uint32_t kVegPayloadVersion     = 1u;
        constexpr uint32_t kMaxPayloadCells       = 4096u;
        constexpr uint32_t kMaxInstancesPerCell   = 65536u;
        constexpr uint32_t kMaxPacketCellsPerSync = 64u;
        constexpr size_t   kMaxPacketBytesPerSync = 4u * 1024u * 1024u;
        constexpr uint32_t kFlagResetAll          = 1u << 0u;
        constexpr aurora::SceneExtensionTypeId kVegetationViewStageSlotId =
            aurora::MakeSceneExtensionTypeId("sky::vegetation::VegetationViewStageState");

        std::optional<aurora::RendererError> ValidateVegetationSnapshot(const VegetationRenderSnapshot &snapshot)
        {
            if (!snapshot.worldId) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload requires valid world"};
            }
            if (snapshot.addedOrUpdated.size() > kMaxPayloadCells || snapshot.removed.size() > kMaxPayloadCells) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload exceeds cell budget"};
            }
            for (const auto &cell : snapshot.addedOrUpdated) {
                if (cell.instances.size() > kMaxInstancesPerCell) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation cell exceeds instance cap"};
                }
            }
            return {};
        }

        static_assert(std::is_trivially_copyable_v<VegetationWindConfig>);
        static_assert(std::is_trivially_copyable_v<VegetationSpeciesStyle>);
        static_assert(std::is_trivially_copyable_v<VegetationRenderConfig>);
        static_assert(std::is_trivially_copyable_v<VegetationInteractor>);
        static_assert(std::is_trivially_copyable_v<VegetationInstance>);

        struct VegPayloadHeader {
            uint32_t               magic           = kVegPayloadMagic;
            uint32_t               version         = kVegPayloadVersion;
            Uuid                   worldId;
            uint64_t               revision        = 0u;
            float                  timeSeconds     = 0.f;
            uint32_t               flags           = 0u;
            uint32_t               interactorCount = 0u;
            uint32_t               addedCount      = 0u;
            uint32_t               removedCount    = 0u;
            uint32_t               reserved        = 0u;
            VegetationWindConfig   wind;
            VegetationRenderConfig config;
        };
        static_assert(std::is_trivially_copyable_v<VegPayloadHeader>);

        struct VegCellWireHeader {
            int32_t  cellX         = 0;
            int32_t  cellY         = 0;
            float    minX          = 0.f;
            float    minY          = 0.f;
            float    minZ          = 0.f;
            float    maxX          = 0.f;
            float    maxY          = 0.f;
            float    maxZ          = 0.f;
            float    densityScale  = 1.f;
            uint32_t instanceCount = 0u;
        };
        static_assert(std::is_trivially_copyable_v<VegCellWireHeader>);

        struct VegCellCoordWire {
            int32_t cellX = 0;
            int32_t cellY = 0;
        };
        static_assert(std::is_trivially_copyable_v<VegCellCoordWire>);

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
    EncodeVegetationRenderPayload(const VegetationRenderSnapshot &snapshot, aurora::ViewportId output)
    {
        if (!snapshot.worldId || !output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload requires valid world and output"};
        }
        if (snapshot.addedOrUpdated.size() > kMaxPayloadCells || snapshot.removed.size() > kMaxPayloadCells) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload exceeds cell budget"};
        }
        const uint32_t interactorCount =
            static_cast<uint32_t>(std::min<size_t>(snapshot.interactors.size(), kMaxVegetationInteractors));

        VegPayloadHeader header;
        header.worldId         = snapshot.worldId;
        header.revision        = snapshot.revision;
        header.timeSeconds     = snapshot.timeSeconds;
        header.flags           = snapshot.resetAll ? kFlagResetAll : 0u;
        header.interactorCount = interactorCount;
        header.addedCount      = static_cast<uint32_t>(snapshot.addedOrUpdated.size());
        header.removedCount    = static_cast<uint32_t>(snapshot.removed.size());
        header.wind            = snapshot.wind;
        header.config          = snapshot.config;

        aurora::FrameExtensionPayload payload;
        payload.feature = Name("vegetation");
        payload.outputs = {output};

        AppendRawBytes(payload.bytes, &header, sizeof(header));
        if (interactorCount > 0u) {
            AppendRawBytes(payload.bytes, snapshot.interactors.data(), static_cast<size_t>(interactorCount) * sizeof(VegetationInteractor));
        }
        for (const auto &rem : snapshot.removed) {
            VegCellCoordWire cw{rem.first, rem.second};
            AppendRawBytes(payload.bytes, &cw, sizeof(cw));
        }
        for (const auto &cell : snapshot.addedOrUpdated) {
            if (cell.instances.size() > kMaxInstancesPerCell) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation cell exceeds instance cap"};
            }
            VegCellWireHeader ch;
            ch.cellX         = cell.cellX;
            ch.cellY         = cell.cellY;
            ch.minX          = cell.bounds.min.x;
            ch.minY          = cell.bounds.min.y;
            ch.minZ          = cell.bounds.min.z;
            ch.maxX          = cell.bounds.max.x;
            ch.maxY          = cell.bounds.max.y;
            ch.maxZ          = cell.bounds.max.z;
            ch.densityScale  = cell.densityScale;
            ch.instanceCount = static_cast<uint32_t>(cell.instances.size());
            AppendRawBytes(payload.bytes, &ch, sizeof(ch));
            if (!cell.instances.empty()) {
                AppendRawBytes(payload.bytes, cell.instances.data(), cell.instances.size() * sizeof(VegetationInstance));
            }
        }
        return payload;
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationRenderSnapshot(VegetationRenderSnapshot snapshot, aurora::ViewportId output)
    {
        if (!output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload requires valid output"};
        }
        if (const auto err = ValidateVegetationSnapshot(snapshot)) {
            return *err;
        }
        if (snapshot.interactors.size() > kMaxVegetationInteractors) {
            snapshot.interactors.resize(kMaxVegetationInteractors);
        }
        auto holder  = std::make_shared<VegetationFrameSnapshot>();
        holder->data = std::move(snapshot);
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("vegetation");
        payload.outputs  = {output};
        payload.snapshot = std::move(holder);
        return payload;
    }

    std::variant<aurora::RendererError, VegetationRenderSnapshot> DecodeVegetationRenderPayload(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.snapshot) {
            if (!payload.bytes.empty()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET,
                                             "Vegetation snapshot payload must not carry trailing wire bytes"};
            }
            const auto *typed = aurora::CastExtensionSnapshot<VegetationFrameSnapshot>(payload.snapshot);
            if (!typed) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation snapshot type mismatch"};
            }
            if (const auto err = ValidateVegetationSnapshot(typed->data)) {
                return *err;
            }
            return typed->data;
        }
        const std::span<const uint8_t> bytes(payload.bytes.data(), payload.bytes.size());
        size_t                         offset = 0u;
        VegPayloadHeader               header;
        if (!ReadStruct(bytes, offset, header)) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation payload header is truncated"};
        }
        if (header.magic != kVegPayloadMagic || header.version != kVegPayloadVersion || !header.worldId) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation payload header is invalid"};
        }
        if (header.interactorCount > kMaxVegetationInteractors || header.addedCount > kMaxPayloadCells || header.removedCount > kMaxPayloadCells) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation payload counts exceed bounds"};
        }

        VegetationRenderSnapshot snap;
        snap.worldId     = header.worldId;
        snap.revision    = header.revision;
        snap.timeSeconds = header.timeSeconds;
        snap.resetAll    = (header.flags & kFlagResetAll) != 0u;
        snap.wind        = header.wind;
        snap.config      = header.config;

        snap.interactors.resize(header.interactorCount);
        for (uint32_t i = 0u; i < header.interactorCount; ++i) {
            if (!ReadStruct(bytes, offset, snap.interactors[i])) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation interactor payload is truncated"};
            }
        }

        snap.removed.resize(header.removedCount);
        for (uint32_t i = 0u; i < header.removedCount; ++i) {
            VegCellCoordWire cw{};
            if (!ReadStruct(bytes, offset, cw)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation removed cell list is truncated"};
            }
            snap.removed[i] = {cw.cellX, cw.cellY};
        }

        snap.addedOrUpdated.resize(header.addedCount);
        for (uint32_t i = 0u; i < header.addedCount; ++i) {
            VegCellWireHeader ch{};
            if (!ReadStruct(bytes, offset, ch)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation cell header is truncated"};
            }
            if (ch.instanceCount > kMaxInstancesPerCell) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation cell instance count exceeds bounds"};
            }
            const size_t instBytes = static_cast<size_t>(ch.instanceCount) * sizeof(VegetationInstance);
            if (offset + instBytes > bytes.size()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation cell instance payload is truncated"};
            }
            auto &cell        = snap.addedOrUpdated[i];
            cell.cellX        = ch.cellX;
            cell.cellY        = ch.cellY;
            cell.bounds       = AABB(Vector3(ch.minX, ch.minY, ch.minZ), Vector3(ch.maxX, ch.maxY, ch.maxZ));
            cell.densityScale = ch.densityScale;
            cell.instances.resize(ch.instanceCount);
            if (instBytes > 0u) {
                std::memcpy(cell.instances.data(), bytes.data() + offset, instBytes);
                offset += instBytes;
            }
        }
        return snap;
    }

    // -------------------------------------------------------------------------
    // VegetationRenderFeature
    // -------------------------------------------------------------------------

    struct VegetationRenderFeature::ViewStageState {
        Uuid                                      worldId;
        float                                     timeSeconds = 0.f;
        aurora::GraphBufferHandle                 nearVertexHandle{};
        aurora::GraphBufferHandle                 nearIndexHandle{};
        aurora::GraphBufferHandle                 farVertexHandle{};
        aurora::GraphBufferHandle                 farIndexHandle{};
        aurora::RasterBufferRange                 nearVisibleRange{};
        aurora::RasterBufferRange                 farVisibleRange{};
        std::optional<aurora::RasterIndirectDraw> nearIndirect;
        std::optional<aurora::RasterIndirectDraw> farIndirect;
        uint32_t                                  directNearCount = 0u;
        uint32_t                                  directFarCount  = 0u;
        bool                                      useGpuPath      = false;
        bool                                      hasDrawable     = false;
    };

    VegetationRenderFeature::VegetationRenderFeature(aurora::ShaderResources resources) : files(std::move(resources)) {}

    VegetationRenderFeature::~VegetationRenderFeature()
    {
        ResetDeviceResources();
    }

    void VegetationRenderFeature::ResetDeviceResources()
    {
        foliageShader      = nullptr;
        depthShader        = nullptr;
        cullResetShader    = nullptr;
        cullPopulateShader = nullptr;
        nearVertexBuffer   = nullptr;
        nearIndexBuffer    = nullptr;
        farVertexBuffer    = nullptr;
        farIndexBuffer     = nullptr;
        nearVertexBytes    = 0u;
        nearIndexBytes     = 0u;
        nearIndexCount     = 0u;
        farVertexBytes     = 0u;
        farIndexBytes      = 0u;
        farIndexCount      = 0u;
        meshesDirty        = true;
        meshesCommitted    = false;
        meshesPendingUploadSeq.reset();
        worlds.clear();
        shaderBackend = aurora::API::DEFAULT;
        shaderEpoch   = 0u;
    }

    std::optional<aurora::RendererError> VegetationRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        if (payload.outputs.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation payload requires at least one output"};
        }
        const auto decoded = DecodeVegetationRenderPayload(payload);
        if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
            return *err;
        }
        return {};
    }

    aurora::FrameOperationResult VegetationRenderFeature::EnsureShaders(aurora::FrameFeaturePrepareContext &context, bool needGpuCull)
    {
        const auto info       = context.GetRendererInfo();
        const bool sameDevice = (shaderBackend == info.backend && shaderEpoch == info.deviceEpoch);
        if (!sameDevice) {
            ResetDeviceResources();
            shaderBackend = info.backend;
            shaderEpoch   = info.deviceEpoch;
        }
        if (foliageShader && depthShader && (!needGpuCull || (cullResetShader && cullPopulateShader))) {
            return aurora::FrameOperationComplete{};
        }
        if (files.mode == aurora::ShaderResourceMode::DEVELOPMENT && !files.sources) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation shader sources are unavailable"};
        }
        if (!foliageShader) {
            auto compiled = CompileRasterProgram(context, files, info.backend, "vegetation/VegetationFoliage.slang", "VSMain", "FSMain");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            foliageShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        if (!depthShader) {
            auto compiled = CompileRasterProgram(context, files, info.backend, "vegetation/VegetationFoliage.slang", "VSMain", "FSDepth");
            if (const auto *err = std::get_if<aurora::FrameError>(&compiled)) {
                return *err;
            }
            depthShader = std::get<aurora::ShaderPtr>(std::move(compiled));
        }
        if (needGpuCull && (!cullResetShader || !cullPopulateShader)) {
            auto rCompiled = CompileComputeProgram(context, files, info.backend, "vegetation/VegetationCull.slang", "CSResetVegetationArgs");
            auto pCompiled =
                CompileComputeProgram(context, files, info.backend, "vegetation/VegetationCull.slang", "CSPopulateAndCullVegetation");
            if (const auto *err = std::get_if<aurora::FrameError>(&rCompiled)) {
                LOG_W(TAG, "Vegetation GPU cull reset shader unavailable (%s); falling back to CPU culling", err->message.c_str());
                cullResetShader    = nullptr;
                cullPopulateShader = nullptr;
            } else if (const auto *err2 = std::get_if<aurora::FrameError>(&pCompiled)) {
                LOG_W(TAG, "Vegetation GPU cull populate shader unavailable (%s); falling back to CPU culling", err2->message.c_str());
                cullResetShader    = nullptr;
                cullPopulateShader = nullptr;
            } else {
                cullResetShader    = std::get<aurora::ShaderPtr>(std::move(rCompiled));
                cullPopulateShader = std::get<aurora::ShaderPtr>(std::move(pCompiled));
            }
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult VegetationRenderFeature::EnsureTierMeshes(aurora::FrameFeaturePrepareContext &context)
    {
        if (nearVertexBuffer && nearIndexBuffer && farVertexBuffer && farIndexBuffer) {
            return aurora::FrameOperationComplete{};
        }

        cachedNearMesh = BuildNearFoliageTuftMesh();
        cachedFarMesh  = BuildFarBillboardPatchMesh();

        nearVertexBytes = static_cast<uint64_t>(cachedNearMesh.vertices.size()) * sizeof(VegetationVertex);
        nearIndexBytes  = static_cast<uint64_t>(cachedNearMesh.indices.size()) * sizeof(uint32_t);
        nearIndexCount  = static_cast<uint32_t>(cachedNearMesh.indices.size());
        farVertexBytes  = static_cast<uint64_t>(cachedFarMesh.vertices.size()) * sizeof(VegetationVertex);
        farIndexBytes   = static_cast<uint64_t>(cachedFarMesh.indices.size()) * sizeof(uint32_t);
        farIndexCount   = static_cast<uint32_t>(cachedFarMesh.indices.size());

        auto makePersistent = [&](uint64_t size, aurora::BufferUsageFlags usage, aurora::BufferPtr &dst) -> aurora::FrameOperationResult {
            aurora::Buffer::Descriptor desc;
            desc.size   = NextBufferCapacity(size, 256u);
            desc.memory = aurora::MemoryType::GPU_ONLY;
            desc.usage  = usage | aurora::BufferUsageFlagBit::TRANSFER_DST;
            auto created = context.CreatePersistentBuffer(desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&created)) {
                return *err;
            }
            dst = std::get<aurora::BufferPtr>(std::move(created));
            return aurora::FrameOperationComplete{};
        };

        if (const auto r = makePersistent(nearVertexBytes, aurora::BufferUsageFlagBit::VERTEX, nearVertexBuffer);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = makePersistent(nearIndexBytes, aurora::BufferUsageFlagBit::INDEX, nearIndexBuffer);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = makePersistent(farVertexBytes, aurora::BufferUsageFlagBit::VERTEX, farVertexBuffer);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = makePersistent(farIndexBytes, aurora::BufferUsageFlagBit::INDEX, farIndexBuffer);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }

        meshesDirty     = true;
        meshesCommitted = false;
        meshesPendingUploadSeq.reset();
        return aurora::FrameOperationComplete{};
    }

    void VegetationRenderFeature::ApplySnapshot(WorldGpuState &world, const VegetationRenderSnapshot &snapshot)
    {
        world.wind        = snapshot.wind;
        world.config      = snapshot.config;
        world.interactors = snapshot.interactors;

        if (snapshot.revision <= world.lastAppliedRevision && !snapshot.resetAll) {
            return;
        }
        if (snapshot.resetAll) {
            world.cells.Clear();
        }
        for (const auto &rem : snapshot.removed) {
            world.cells.RemoveCell(rem.first, rem.second);
        }
        for (const auto &cell : snapshot.addedOrUpdated) {
            world.cells.UpsertCell(cell);
        }
        world.lastAppliedRevision = snapshot.revision;
        stats.residentCells       = world.cells.GetResidentCellCount();
        stats.residentInstances   = world.cells.GetResidentInstanceCount();
    }

    aurora::FrameOperationResult VegetationRenderFeature::Prepare(aurora::FrameFeaturePrepareContext &context)
    {
        return OnPrepare(context);
    }

    aurora::FrameOperationResult VegetationRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        bool                                  anyVegetation = false;
        bool                                  needGpuCull   = false;
        std::vector<VegetationRenderSnapshot> decodedSnapshots;

        for (const auto &ext : context.GetInputs().prepared->extensions) {
            if (ext.feature != GetName()) {
                continue;
            }
            auto decoded = DecodeVegetationRenderPayload(ext);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            auto &snap    = std::get<VegetationRenderSnapshot>(decoded);
            anyVegetation = true;
            if (snap.config.preferGpuDriven) {
                needGpuCull = true;
            }
            decodedSnapshots.push_back(std::move(snap));
        }
        if (!anyVegetation) {
            return aurora::FrameOperationComplete{};
        }

        if (const auto r = EnsureShaders(context, needGpuCull); std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = EnsureTierMeshes(context); std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        for (const auto &snap : decodedSnapshots) {
            ApplySnapshot(worlds[snap.worldId], snap);
        }
        return aurora::FrameOperationComplete{};
    }

    std::variant<aurora::FrameError, std::shared_ptr<VegetationRenderFeature::ViewStageState>>
    VegetationRenderFeature::BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                                 const aurora::SceneStageViewContext &viewStage,
                                                 const aurora::FrameExtensionPayload &payload)
    {
        if (!foliageShader) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation shaders are unavailable"};
        }

        auto decoded = DecodeVegetationRenderPayload(payload);
        if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
        }
        const auto &snap  = std::get<VegetationRenderSnapshot>(decoded);
        auto        wIter = worlds.find(snap.worldId);
        if (wIter == worlds.end() || !nearVertexBuffer || !nearIndexBuffer || !farVertexBuffer || !farIndexBuffer) {
            return std::shared_ptr<ViewStageState>{};
        }
        auto &world = wIter->second;

        const Matrix4                &viewProj  = viewStage.jitteredViewProjection;
        const Vector3                 cameraPos = viewStage.view.view.cameraPosition;
        const VegetationFrustumPlanes frustum   = ExtractVegetationFrustumPlanes(viewProj);

        VegetationCellCullResult cullRes;
        world.cells.GatherVisibleCellCandidates(frustum, cameraPos, world.config, cullRes);
        stats.lastVisibleCells       = cullRes.visibleCells;
        stats.lastCulledCells        = cullRes.culledCells;
        stats.lastSkippedEmptyCells  = cullRes.skippedEmptyCells;
        stats.lastCandidateInstances = static_cast<uint32_t>(cullRes.candidates.size());

        if (cullRes.candidates.empty()) {
            return std::shared_ptr<ViewStageState>{};
        }

        const uint64_t frameSeq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;

        // Idempotent buffer imports keyed on frame-commit status (never flips mid-graph across views/stages).
        auto nVbImp = context.ImportBuffer(nearVertexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&nVbImp)) {
            return *err;
        }
        auto nIbImp = context.ImportBuffer(nearIndexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&nIbImp)) {
            return *err;
        }
        auto fVbImp = context.ImportBuffer(farVertexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&fVbImp)) {
            return *err;
        }
        auto fIbImp = context.ImportBuffer(farIndexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
        if (const auto *err = std::get_if<aurora::FrameError>(&fIbImp)) {
            return *err;
        }
        const auto nearVertexHandle = std::get<aurora::GraphBufferHandle>(nVbImp);
        const auto nearIndexHandle  = std::get<aurora::GraphBufferHandle>(nIbImp);
        const auto farVertexHandle  = std::get<aurora::GraphBufferHandle>(fVbImp);
        const auto farIndexHandle   = std::get<aurora::GraphBufferHandle>(fIbImp);

        if (meshesDirty && meshesPendingUploadSeq != frameSeq) {
            auto uploadMesh = [&](std::span<const std::byte> bytes, aurora::BufferUsageFlags usage, aurora::GraphBufferHandle dst,
                                  const char *label) -> aurora::FrameOperationResult {
                auto up = context.Upload(bytes, usage | aurora::BufferUsageFlagBit::TRANSFER_SRC);
                if (const auto *err = std::get_if<aurora::FrameError>(&up)) {
                    return *err;
                }
                const auto &r = std::get<aurora::RasterBufferRange>(up);
                return context.Copy(aurora::BufferCopyPass{r.buffer, dst, r.offset, 0u, r.size, true, label});
            };
            if (const auto r = uploadMesh(std::as_bytes(std::span{cachedNearMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX, nearVertexHandle,
                                          "vegetation.upload.near_vb");
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            if (const auto r = uploadMesh(std::as_bytes(std::span{cachedNearMesh.indices}), aurora::BufferUsageFlagBit::INDEX, nearIndexHandle,
                                          "vegetation.upload.near_ib");
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            if (const auto r = uploadMesh(std::as_bytes(std::span{cachedFarMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX, farVertexHandle,
                                          "vegetation.upload.far_vb");
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            if (const auto r = uploadMesh(std::as_bytes(std::span{cachedFarMesh.indices}), aurora::BufferUsageFlagBit::INDEX, farIndexHandle,
                                          "vegetation.upload.far_ib");
                const auto *err = std::get_if<aurora::FrameError>(&r)) {
                return *err;
            }
            meshesPendingUploadSeq = frameSeq;
        }

        const bool useGpuPath = world.config.preferGpuDriven && cullResetShader && cullPopulateShader;

        auto state              = std::make_shared<ViewStageState>();
        state->worldId          = snap.worldId;
        state->timeSeconds      = snap.timeSeconds;
        state->nearVertexHandle = nearVertexHandle;
        state->nearIndexHandle  = nearIndexHandle;
        state->farVertexHandle  = farVertexHandle;
        state->farIndexHandle   = farIndexHandle;
        state->useGpuPath       = useGpuPath;

        if (useGpuPath) {
            const uint64_t candBytes = static_cast<uint64_t>(cullRes.candidates.size()) * sizeof(GpuVegetationInstance);
            auto           upCand    = context.Upload(std::as_bytes(std::span{cullRes.candidates}), aurora::BufferUsageFlagBit::STORAGE);
            if (const auto *err = std::get_if<aurora::FrameError>(&upCand)) {
                return *err;
            }
            const auto &candRange = std::get<aurora::RasterBufferRange>(upCand);

            aurora::Buffer::Descriptor visDesc;
            visDesc.size   = NextBufferCapacity(candBytes, 256u);
            visDesc.memory = aurora::MemoryType::GPU_ONLY;
            visDesc.usage  = aurora::BufferUsageFlagBit::STORAGE;
            auto nearVisBuf = context.CreateBuffer(visDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&nearVisBuf)) {
                return *err;
            }
            auto farVisBuf = context.CreateBuffer(visDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&farVisBuf)) {
                return *err;
            }
            const auto nearVisHandle = std::get<aurora::GraphBufferHandle>(nearVisBuf);
            const auto farVisHandle  = std::get<aurora::GraphBufferHandle>(farVisBuf);

            aurora::Buffer::Descriptor indDesc;
            indDesc.size   = 64u;
            indDesc.memory = aurora::MemoryType::GPU_ONLY;
            indDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::INDIRECT;
            auto indBuf    = context.CreateBuffer(indDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&indBuf)) {
                return *err;
            }
            const auto indHandle = std::get<aurora::GraphBufferHandle>(indBuf);

            shared::VegetationCullParams cullParams{};
            for (uint32_t i = 0u; i < 6u; ++i) {
                cullParams.frustumPlanes[i] = frustum.planes[i];
            }
            cullParams.cameraPosHeight = {cameraPos.x, cameraPos.y, cameraPos.z, world.config.maxVegetationHeight};
            cullParams.cullCounts      = {static_cast<float>(cullRes.candidates.size()), static_cast<float>(nearIndexCount),
                                          static_cast<float>(farIndexCount), 0.f};
            cullParams.tierParams      = {world.config.nearTierDistance, world.config.farTierDistance, world.config.maxDrawDistance,
                                          world.config.fadeWidth};

            auto upCull = context.WriteUniform(shared::VegetationCullPassBindings::gCull.set, shared::VegetationCullPassBindings::gCull.binding,
                                               std::as_bytes(std::span{&cullParams, 1}));
            if (const auto *err = std::get_if<aurora::FrameError>(&upCull)) {
                return *err;
            }
            const auto &cullUbo = std::get<aurora::RasterUniformBinding>(upCull);

            {
                aurora::FrameComputePass    resetPass;
                aurora::ComputeBindingDraft draft;
                resetPass.shader       = cullResetShader;
                resetPass.profileLabel = "vegetation.gpu.reset_args";
                resetPass.dispatch     = aurora::CmdDispatch{1u, 1u, 1u};
                draft.buffers.push_back({shared::VegetationCullPassBindings::gCull.set, shared::VegetationCullPassBindings::gCull.binding,
                                         cullUbo.range, cullUbo.dynamicOffset, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::VegetationCullPassBindings::gIndirectArgs.set,
                                         shared::VegetationCullPassBindings::gIndirectArgs.binding, {indHandle, 0u, 40u}, 0u,
                                         aurora::FrameAccessMode::WRITE});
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
                cullPass.shader       = cullPopulateShader;
                cullPass.profileLabel = "vegetation.gpu.cull_instances";
                cullPass.dispatch     = aurora::CmdDispatch{(static_cast<uint32_t>(cullRes.candidates.size()) + 63u) / 64u, 1u, 1u};
                draft.buffers.push_back({shared::VegetationCullPassBindings::gCull.set, shared::VegetationCullPassBindings::gCull.binding,
                                         cullUbo.range, cullUbo.dynamicOffset, aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::VegetationCullPassBindings::gCandidateInstances.set,
                                         shared::VegetationCullPassBindings::gCandidateInstances.binding, candRange, 0u,
                                         aurora::FrameAccessMode::READ});
                draft.buffers.push_back({shared::VegetationCullPassBindings::gVisibleNearInstances.set,
                                         shared::VegetationCullPassBindings::gVisibleNearInstances.binding, {nearVisHandle, 0u, visDesc.size}, 0u,
                                         aurora::FrameAccessMode::WRITE});
                draft.buffers.push_back({shared::VegetationCullPassBindings::gVisibleFarInstances.set,
                                         shared::VegetationCullPassBindings::gVisibleFarInstances.binding, {farVisHandle, 0u, visDesc.size}, 0u,
                                         aurora::FrameAccessMode::WRITE});
                draft.buffers.push_back({shared::VegetationCullPassBindings::gIndirectArgs.set,
                                         shared::VegetationCullPassBindings::gIndirectArgs.binding, {indHandle, 0u, 40u}, 0u,
                                         aurora::FrameAccessMode::READ_WRITE});
                if (const auto r = aurora::SetComputeBindings(cullPass, std::move(draft)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = context.Compute(std::move(cullPass)); const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
            }

            state->nearVisibleRange = {nearVisHandle, 0u, visDesc.size};
            state->farVisibleRange  = {farVisHandle, 0u, visDesc.size};
            state->nearIndirect     = aurora::RasterIndirectDraw{{indHandle, 0u, 20u}, 1u, 0u};
            state->farIndirect      = aurora::RasterIndirectDraw{{indHandle, 20u, 20u}, 1u, 0u};
            state->hasDrawable      = true;
            ++stats.gpuDrivenFrames;
        } else {
            std::vector<GpuVegetationInstance> nearVis;
            std::vector<GpuVegetationInstance> farVis;
            VegetationCellManager::CullInstancesCpu(cullRes.candidates, frustum, cameraPos, world.config, nearVis, farVis);
            stats.lastCpuNearInstances = static_cast<uint32_t>(nearVis.size());
            stats.lastCpuFarInstances  = static_cast<uint32_t>(farVis.size());
            ++stats.cpuFallbackFrames;
            if (nearVis.empty() && farVis.empty()) {
                return std::shared_ptr<ViewStageState>{};
            }
            if (!nearVis.empty()) {
                auto upNear = context.Upload(std::as_bytes(std::span{nearVis}), aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *err = std::get_if<aurora::FrameError>(&upNear)) {
                    return *err;
                }
                state->nearVisibleRange = std::get<aurora::RasterBufferRange>(upNear);
                state->directNearCount  = static_cast<uint32_t>(nearVis.size());
            }
            if (!farVis.empty()) {
                auto upFar = context.Upload(std::as_bytes(std::span{farVis}), aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *err = std::get_if<aurora::FrameError>(&upFar)) {
                    return *err;
                }
                state->farVisibleRange = std::get<aurora::RasterBufferRange>(upFar);
                state->directFarCount  = static_cast<uint32_t>(farVis.size());
            }
            state->hasDrawable = true;
        }

        if (auto *bb = aurora::BlackboardFromStageContext(viewStage)) {
            bb->SetSlot(kVegetationViewStageSlotId, state);
        }
        return state;
    }

    aurora::FrameOperationResult VegetationRenderFeature::BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                                           const aurora::SceneStageViewContext &viewStage,
                                                                           const aurora::FrameExtensionPayload &payload)
    {
        const auto *bb = aurora::BlackboardFromStageContext(viewStage);
        if (!bb || bb->shadowAtlas.graph == 0 || bb->shadowCascadeCount == 0u || bb->shadowResolution == 0u || !depthShader || !nearVertexBuffer ||
            !nearIndexBuffer) {
            return aurora::FrameOperationComplete{};
        }
        auto state = bb->GetSlot<ViewStageState>(kVegetationViewStageSlotId);
        Uuid  worldId;
        float timeSeconds = 0.f;
        aurora::GraphBufferHandle nearVbHandle{};
        aurora::GraphBufferHandle nearIbHandle{};
        if (state) {
            worldId      = state->worldId;
            timeSeconds  = state->timeSeconds;
            nearVbHandle = state->nearVertexHandle;
            nearIbHandle = state->nearIndexHandle;
        } else {
            auto decoded = DecodeVegetationRenderPayload(payload);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            const auto &snap = std::get<VegetationRenderSnapshot>(decoded);
            worldId          = snap.worldId;
            timeSeconds      = snap.timeSeconds;
        }
        const auto wIter = worlds.find(worldId);
        if (wIter == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto   &world     = wIter->second;
        const Vector3 cameraPos = viewStage.view.view.cameraPosition;

        // Gather near-tier shadow casters without camera-frustum culling so off-screen foliage casts shadows into view.
        std::vector<GpuVegetationInstance> shadowInstances;
        world.cells.GatherShadowCandidates(cameraPos, world.config, shadowInstances);
        if (shadowInstances.empty()) {
            return aurora::FrameOperationComplete{};
        }

        if (nearVbHandle.graph == 0 || nearIbHandle.graph == 0) {
            auto nVbImp = context.ImportBuffer(nearVertexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
            if (const auto *err = std::get_if<aurora::FrameError>(&nVbImp)) {
                return *err;
            }
            auto nIbImp = context.ImportBuffer(nearIndexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
            if (const auto *err = std::get_if<aurora::FrameError>(&nIbImp)) {
                return *err;
            }
            nearVbHandle = std::get<aurora::GraphBufferHandle>(nVbImp);
            nearIbHandle = std::get<aurora::GraphBufferHandle>(nIbImp);
            const uint64_t frameSeq = context.GetInputs().prepared ? context.GetInputs().prepared->packetSequence : 0u;
            if (meshesDirty && meshesPendingUploadSeq != frameSeq) {
                // Upload both near and far tier buffers together so OnFrameCommitted never marks far buffers committed while uninitialized.
                auto fVbImp = context.ImportBuffer(farVertexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
                if (const auto *err = std::get_if<aurora::FrameError>(&fVbImp)) {
                    return *err;
                }
                auto fIbImp = context.ImportBuffer(farIndexBuffer, aurora::CopyBufferState::COMMON, aurora::CopyBufferState::COMMON, meshesCommitted);
                if (const auto *err = std::get_if<aurora::FrameError>(&fIbImp)) {
                    return *err;
                }
                const auto farVbHandle = std::get<aurora::GraphBufferHandle>(fVbImp);
                const auto farIbHandle = std::get<aurora::GraphBufferHandle>(fIbImp);
                auto uploadMesh = [&](std::span<const std::byte> bytes, aurora::BufferUsageFlags usage, aurora::GraphBufferHandle dst,
                                      const char *label) -> aurora::FrameOperationResult {
                    auto up = context.Upload(bytes, usage | aurora::BufferUsageFlagBit::TRANSFER_SRC);
                    if (const auto *err = std::get_if<aurora::FrameError>(&up)) {
                        return *err;
                    }
                    const auto &r = std::get<aurora::RasterBufferRange>(up);
                    return context.Copy(aurora::BufferCopyPass{r.buffer, dst, r.offset, 0u, r.size, true, label});
                };
                if (const auto r = uploadMesh(std::as_bytes(std::span{cachedNearMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX, nearVbHandle,
                                              "vegetation.upload.near_vb");
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = uploadMesh(std::as_bytes(std::span{cachedNearMesh.indices}), aurora::BufferUsageFlagBit::INDEX, nearIbHandle,
                                              "vegetation.upload.near_ib");
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = uploadMesh(std::as_bytes(std::span{cachedFarMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX, farVbHandle,
                                              "vegetation.upload.far_vb");
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                if (const auto r = uploadMesh(std::as_bytes(std::span{cachedFarMesh.indices}), aurora::BufferUsageFlagBit::INDEX, farIbHandle,
                                              "vegetation.upload.far_ib");
                    const auto *err = std::get_if<aurora::FrameError>(&r)) {
                    return *err;
                }
                meshesPendingUploadSeq = frameSeq;
            }
        }

        auto upShadow = context.Upload(std::as_bytes(std::span{shadowInstances}), aurora::BufferUsageFlagBit::STORAGE);
        if (const auto *err = std::get_if<aurora::FrameError>(&upShadow)) {
            return *err;
        }
        const auto     shadowRange   = std::get<aurora::RasterBufferRange>(upShadow);
        const uint32_t shadowCount   = static_cast<uint32_t>(shadowInstances.size());
        const uint32_t actorCount    = static_cast<uint32_t>(std::min<size_t>(world.interactors.size(), kMaxVegetationInteractors));
        const uint32_t cascadeCount  = std::min<uint32_t>(bb->shadowCascadeCount, static_cast<uint32_t>(bb->shadowCascadeProjections.size()));

        Vector3 shadowMin(shadowInstances[0].inst0.x, shadowInstances[0].inst0.y, shadowInstances[0].inst0.z);
        Vector3 shadowMax = shadowMin;
        for (const auto &inst : shadowInstances) {
            shadowMin.x = std::min(shadowMin.x, inst.inst0.x);
            shadowMin.y = std::min(shadowMin.y, inst.inst0.y);
            shadowMin.z = std::min(shadowMin.z, inst.inst0.z);
            shadowMax.x = std::max(shadowMax.x, inst.inst0.x);
            shadowMax.y = std::max(shadowMax.y, inst.inst0.y);
            shadowMax.z = std::max(shadowMax.z, inst.inst0.z);
        }
        const float maxH  = std::max(world.config.maxVegetationHeight, 0.5f);
        const float padXZ = std::max(1.5f, maxH * 0.5f);
        shadowMin -= Vector3(padXZ, 0.5f, padXZ);
        shadowMax += Vector3(padXZ, maxH, padXZ);

        shared::VegetationPassParams params{};
        params.cameraPosition  = {cameraPos.x, cameraPos.y, cameraPos.z, timeSeconds};
        params.windDirStrength = {world.wind.direction.x, world.wind.direction.y, world.wind.direction.z, world.wind.strength};
        params.windParams      = {world.wind.gustFrequency, world.wind.turbulenceScale, world.wind.bendStiffness, 1.f};
        params.tierParams      = {world.config.nearTierDistance, world.config.farTierDistance, world.config.maxDrawDistance,
                                  world.config.fadeWidth};
        params.mediumColor     = {0.f, 0.f, 0.f, static_cast<float>(actorCount)};
        for (uint32_t i = 0u; i < kMaxVegetationStyles; ++i) {
            const auto &st             = world.config.styles[i];
            params.speciesBaseColor[i] = st.baseColor;
            params.speciesTipColor[i]  = st.tipColor;
            params.speciesDims[i]      = {st.width, st.height, st.densityWeight, 0.f};
        }
        for (uint32_t i = 0u; i < actorCount; ++i) {
            const auto &act       = world.interactors[i];
            params.interactors[i] = {act.position.x, act.position.y, act.position.z, act.radius};
            float *strengthSlots  = &params.interactorStrengths[i >> 2u].x;
            strengthSlots[i & 3u] = act.strength;
        }

        for (uint32_t cascade = 0u; cascade < cascadeCount; ++cascade) {
            auto cascadeFrustum      = ExtractVegetationFrustumPlanes(bb->shadowCascadeProjections[cascade]);
            // Omit near plane so upstream off-frustum shadow casters are not culled (vertex shader pancakes z >= 0).
            cascadeFrustum.planes[4] = Vector4(0.f, 0.f, 0.f, 1.f);
            if (!AabbIntersectsVegetationFrustum(cascadeFrustum, shadowMin, shadowMax)) {
                continue;
            }
            params.viewProjection = bb->shadowCascadeProjections[cascade];

            aurora::PassResourceBindings bindings(shared::GetVegetationFoliagePassReflection());
            if (const auto r = bindings.UniformData(shared::VegetationFoliagePassBindings::gVegetation, params);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Storage(shared::VegetationFoliagePassBindings::gVisibleInstances, shadowRange);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::RasterDraw draw;
            draw.shader   = depthShader;
            draw.scissor  = {{0, 0}, {bb->shadowResolution, bb->shadowResolution}};
            draw.cullMode = aurora::CullModeFlagBits::NONE;
            draw.depth    = {true, true, aurora::CompareOp::LESS_OR_EQUAL};
            draw.vertices.push_back(aurora::RasterVertexStream{
                .range  = {nearVbHandle, 0u, nearVertexBytes},
                .stride = sizeof(VegetationVertex),
                .rate   = aurora::VertexInputRate::PER_VERTEX,
            });
            draw.attributes.push_back(aurora::RasterVertexAttribute{0u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, position)),
                                                                    aurora::Format::F_RGB32, "POSITION", 0u});
            draw.attributes.push_back(aurora::RasterVertexAttribute{1u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, normal)),
                                                                    aurora::Format::F_RGB32, "NORMAL", 0u});
            draw.attributes.push_back(aurora::RasterVertexAttribute{2u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, uvMeta)),
                                                                    aurora::Format::F_RGBA32, "TEXCOORD", 0u});
            draw.indexed = aurora::RasterIndexedDraw{
                .range   = {nearIbHandle, 0u, nearIndexBytes},
                .type    = aurora::IndexType::U32,
                .command = aurora::CmdDrawIndexed{nearIndexCount, shadowCount, 0u, 0, 0u},
            };

            const aurora::PassResourceBindings *groups[] = {&bindings};
            if (const auto r = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::FrameRasterPass shadowPass;
            shadowPass.profileLabel = "vegetation.shadow.csm";
            shadowPass.depth        = aurora::RasterDepthAttachment{
                .image    = bb->shadowAtlas,
                .load     = aurora::LoadOp::LOAD,
                .store    = aurora::StoreOp::STORE,
                .clear    = 1.f,
                .view     = {.mip = 0u, .layer = cascade},
                .readOnly = false,
            };
            shadowPass.draws.push_back(std::move(draw));
            if (const auto r = context.Raster(std::move(shadowPass)); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult VegetationRenderFeature::BuildOpaqueStage(aurora::FrameGraphBuildContext        &context,
                                                                           const aurora::SceneStageViewContext   &viewStage,
                                                                           const aurora::FrameExtensionPayload   &payload,
                                                                           std::shared_ptr<const ViewStageState>  precomputed)
    {
        if (!viewStage.depth.graph || !foliageShader) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation scene attachments or shaders are unavailable"};
        }
        const auto *bb = aurora::BlackboardFromStageContext(viewStage);
        if (!precomputed && bb) {
            precomputed = bb->GetSlot<ViewStageState>(kVegetationViewStageSlotId);
        }
        if (!precomputed) {
            auto computed = BuildPreViewCompute(context, viewStage, payload);
            if (const auto *err = std::get_if<aurora::FrameError>(&computed)) {
                return *err;
            }
            precomputed = std::get<std::shared_ptr<ViewStageState>>(std::move(computed));
        }
        if (!precomputed || !precomputed->hasDrawable) {
            return aurora::FrameOperationComplete{};
        }

        const auto wIter = worlds.find(precomputed->worldId);
        if (wIter == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto   &world     = wIter->second;
        const Vector3 cameraPos = viewStage.view.view.cameraPosition;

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

        shared::VegetationPassParams baseParams{};
        baseParams.viewProjection  = viewStage.jitteredViewProjection;
        baseParams.cameraPosition  = {cameraPos.x, cameraPos.y, cameraPos.z, precomputed->timeSeconds};
        baseParams.windDirStrength = {world.wind.direction.x, world.wind.direction.y, world.wind.direction.z, world.wind.strength};
        baseParams.windParams      = {world.wind.gustFrequency, world.wind.turbulenceScale, world.wind.bendStiffness, 0.f};
        baseParams.tierParams      = {world.config.nearTierDistance, world.config.farTierDistance, world.config.maxDrawDistance,
                                      world.config.fadeWidth};
        baseParams.sunDirection    = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
        baseParams.sunColor        = {sunColor.x, sunColor.y, sunColor.z, ambientInt};
        baseParams.medium          = {fog.extinction, fog.baseHeight, fog.scaleHeight > 1e-4f ? (1.f / fog.scaleHeight) : 0.f, fog.maxDistance};

        const uint32_t actorCount = static_cast<uint32_t>(std::min<size_t>(world.interactors.size(), kMaxVegetationInteractors));
        baseParams.mediumColor    = {fog.color.x, fog.color.y, fog.color.z, static_cast<float>(actorCount)};

        for (uint32_t i = 0u; i < kMaxVegetationStyles; ++i) {
            const auto &st                 = world.config.styles[i];
            baseParams.speciesBaseColor[i] = st.baseColor;
            baseParams.speciesTipColor[i]  = st.tipColor;
            baseParams.speciesDims[i]      = {st.width, st.height, st.densityWeight, 0.f};
        }
        for (uint32_t i = 0u; i < actorCount; ++i) {
            const auto &act           = world.interactors[i];
            baseParams.interactors[i] = {act.position.x, act.position.y, act.position.z, act.radius};
            float *strengthSlots      = &baseParams.interactorStrengths[i >> 2u].x;
            strengthSlots[i & 3u]     = act.strength;
        }

        aurora::FrameRasterPass rasterPass;
        rasterPass.profileLabel = precomputed->useGpuPath ? "vegetation.foliage.gpu" : "vegetation.foliage.cpu";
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

        auto appendTierDraw = [&](aurora::GraphBufferHandle vb, uint64_t vbBytes, aurora::GraphBufferHandle ib, uint64_t ibBytes,
                                  uint32_t idxCount, const aurora::RasterBufferRange &visRange,
                                  const std::optional<aurora::RasterIndirectDraw> &indirect, uint32_t directCount,
                                  float tierMode) -> aurora::FrameOperationResult {
            if (!indirect && directCount == 0u) {
                return aurora::FrameOperationComplete{};
            }
            shared::VegetationPassParams tierParams = baseParams;
            tierParams.windParams.w                 = tierMode;

            aurora::PassResourceBindings bindings(shared::GetVegetationFoliagePassReflection());
            if (const auto r = bindings.UniformData(shared::VegetationFoliagePassBindings::gVegetation, tierParams);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            if (const auto r = bindings.Storage(shared::VegetationFoliagePassBindings::gVisibleInstances, visRange);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }

            aurora::RasterDraw draw;
            draw.shader   = foliageShader;
            draw.scissor  = {{0, 0}, viewStage.extent};
            draw.cullMode = aurora::CullModeFlagBits::NONE;
            draw.depth    = {true, true, viewStage.reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL};
            draw.vertices.push_back(aurora::RasterVertexStream{
                .range  = {vb, 0u, vbBytes},
                .stride = sizeof(VegetationVertex),
                .rate   = aurora::VertexInputRate::PER_VERTEX,
            });
            draw.attributes.push_back(
                aurora::RasterVertexAttribute{0u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, position)), aurora::Format::F_RGB32,
                                              "POSITION", 0u});
            draw.attributes.push_back(
                aurora::RasterVertexAttribute{1u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, normal)), aurora::Format::F_RGB32,
                                              "NORMAL", 0u});
            draw.attributes.push_back(
                aurora::RasterVertexAttribute{2u, 0u, static_cast<uint32_t>(offsetof(VegetationVertex, uvMeta)), aurora::Format::F_RGBA32,
                                              "TEXCOORD", 0u});
            draw.indexed = aurora::RasterIndexedDraw{
                .range   = {ib, 0u, ibBytes},
                .type    = aurora::IndexType::U32,
                .command = indirect ? aurora::CmdDrawIndexed{} : aurora::CmdDrawIndexed{idxCount, directCount, 0u, 0, 0u},
            };
            if (indirect) {
                draw.indirect = *indirect;
            }

            const aurora::PassResourceBindings *groups[] = {&bindings};
            if (const auto r = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
            rasterPass.draws.push_back(std::move(draw));
            return aurora::FrameOperationComplete{};
        };

        if (const auto r = appendTierDraw(precomputed->nearVertexHandle, nearVertexBytes, precomputed->nearIndexHandle, nearIndexBytes,
                                          nearIndexCount, precomputed->nearVisibleRange, precomputed->nearIndirect, precomputed->directNearCount,
                                          0.f);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = appendTierDraw(precomputed->farVertexHandle, farVertexBytes, precomputed->farIndexHandle, farIndexBytes, farIndexCount,
                                          precomputed->farVisibleRange, precomputed->farIndirect, precomputed->directFarCount, 1.f);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }

        if (rasterPass.draws.empty()) {
            return aurora::FrameOperationComplete{};
        }
        return context.Raster(std::move(rasterPass));
    }

    aurora::FrameOperationResult VegetationRenderFeature::OnBuildStage(aurora::RenderStage                  stage,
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
            return BuildShadowStage(context, viewStage, payload);
        }
        if (stage == aurora::RenderStage::OPAQUE) {
            return BuildOpaqueStage(context, viewStage, payload, nullptr);
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult VegetationRenderFeature::Build(aurora::FrameGraphBuildContext        &context,
                                                                const aurora::SceneRenderStageContext &stage,
                                                                const aurora::FrameExtensionPayload   &payload)
    {
        const auto target = context.GetOutput(stage.view.view.output);
        if (!target) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation scene target is unavailable"};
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

    void VegetationRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        if (meshesPendingUploadSeq && *meshesPendingUploadSeq <= sequence) {
            meshesDirty     = false;
            meshesCommitted = true;
            meshesPendingUploadSeq.reset();
        }
    }

    void VegetationRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        if (meshesPendingUploadSeq && *meshesPendingUploadSeq == sequence) {
            meshesPendingUploadSeq.reset();
        }
    }

    void VegetationRenderFeature::OnDeviceReset()
    {
        ResetDeviceResources();
    }

    void VegetationRenderFeature::OnRetired()
    {
        ResetDeviceResources();
    }

    // -------------------------------------------------------------------------
    // VegetationRenderSource & AuroraSceneVegetationAdaptor
    // -------------------------------------------------------------------------

    void VegetationRenderSource::OnCellLoaded(const Uuid &worldId, const VegetationRenderCell &cell)
    {
        if (!worldId) {
            return;
        }
        auto         &track = worlds[worldId];
        const CellKey key{cell.cellX, cell.cellY};
        track.resident[key] = cell;
        std::erase(track.pendingRemoved, key);
        if (!track.needsFullSync && std::ranges::find(track.pendingAdded, key) == track.pendingAdded.end()) {
            track.pendingAdded.push_back(key);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnCellUnloaded(const Uuid &worldId, int32_t cellX, int32_t cellY)
    {
        const auto it = worlds.find(worldId);
        if (it == worlds.end()) {
            return;
        }
        auto         &track = it->second;
        const CellKey key{cellX, cellY};
        track.resident.erase(key);
        std::erase(track.pendingAdded, key);
        if (!track.needsFullSync && std::ranges::find(track.pendingRemoved, key) == track.pendingRemoved.end()) {
            track.pendingRemoved.push_back(key);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnRenderConfigChanged(const Uuid                   &worldId,
                                                       const VegetationWindConfig   &wind,
                                                       const VegetationRenderConfig &config)
    {
        if (!worldId) {
            return;
        }
        auto &track  = worlds[worldId];
        track.wind   = wind;
        track.config = config;
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnInteractorsUpdated(const Uuid &worldId, const std::vector<VegetationInteractor> &interactors)
    {
        if (!worldId) {
            return;
        }
        auto &track       = worlds[worldId];
        track.interactors = interactors;
        if (track.interactors.size() > kMaxVegetationInteractors) {
            track.interactors.resize(kMaxVegetationInteractors);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::RemoveWorld(const Uuid &worldId)
    {
        worlds.erase(worldId);
    }

    void VegetationRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid()) {
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        }
        registeredScene = {};
        hostEpoch       = 0u;
        deviceEpoch     = 0u;
    }

    bool VegetationRenderSource::HasPendingSync() const
    {
        for (const auto &[worldId, track] : worlds) {
            if (track.needsFullSync || !track.pendingAdded.empty() || !track.pendingRemoved.empty() || track.sentRevision < track.latestRevision) {
                return true;
            }
        }
        return false;
    }

    std::optional<aurora::RendererError>
    VegetationRenderSource::Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch || !context.renderer.deviceEpoch) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Vegetation source requires an active renderer"};
        }
        if (context.shaders.mode == aurora::ShaderResourceMode::DEVELOPMENT && !context.shaders.sources) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Vegetation host shader resources are unavailable"};
        }

        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch || deviceEpoch != context.renderer.deviceEpoch;
        auto       candidate  = newSession ? std::make_shared<VegetationRenderFeature>(context.shaders) : feature;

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

            VegetationRenderSnapshot delta;
            delta.worldId     = view.world;
            delta.timeSeconds = static_cast<float>(packet.timeSeconds);
            delta.wind        = track.wind;
            delta.config      = track.config;
            delta.interactors = track.interactors;

            const bool firstViewForWorld = !commitStates.contains(view.world);
            auto      &commit            = commitStates[view.world];

            if (firstViewForWorld && (newSession || track.needsFullSync)) {
                track.pendingAdded.clear();
                track.pendingAdded.reserve(track.resident.size());
                for (const auto &[key, cell] : track.resident) {
                    track.pendingAdded.push_back(key);
                }
                track.pendingRemoved.clear();

                delta.resetAll        = true;
                commit.clearFullSync  = true;
                commit.advanceRev     = true;
                size_t estimatedBytes = sizeof(VegPayloadHeader) + delta.interactors.size() * sizeof(VegetationInteractor);
                for (const auto &key : track.pendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t cellBytes = sizeof(VegCellWireHeader) + found->second.instances.size() * sizeof(VegetationInstance);
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= kMaxPacketCellsPerSync || estimatedBytes + cellBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += cellBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else if (firstViewForWorld &&
                       (track.sentRevision < track.latestRevision || !track.pendingAdded.empty() || !track.pendingRemoved.empty())) {
                delta.resetAll      = false;
                delta.removed       = track.pendingRemoved;
                commit.clearRemoved = true;
                commit.advanceRev   = true;
                size_t estimatedBytes = sizeof(VegPayloadHeader) + delta.interactors.size() * sizeof(VegetationInteractor) +
                                        delta.removed.size() * sizeof(VegCellCoordWire);
                for (const auto &key : track.pendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t cellBytes = sizeof(VegCellWireHeader) + found->second.instances.size() * sizeof(VegetationInstance);
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= kMaxPacketCellsPerSync || estimatedBytes + cellBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += cellBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else {
                // Steady-state frame: lightweight wind/time/interactor update, zero cell re-upload.
                delta.revision = track.emittedRevision;
                delta.resetAll = false;
            }

            auto encoded = EncodeVegetationRenderSnapshot(std::move(delta), view.output);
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

    AuroraSceneVegetationAdaptor::~AuroraSceneVegetationAdaptor()
    {
        OnWorldDetached();
    }

    void AuroraSceneVegetationAdaptor::OnWorldAttached(const Uuid &inWorldId)
    {
        worldId = inWorldId;
    }

    void AuroraSceneVegetationAdaptor::OnWorldDetached()
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->RemoveWorld(worldId);
            }
            worldId = {};
        }
    }

    void AuroraSceneVegetationAdaptor::OnCellLoaded(const VegetationRenderCell &cell)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnCellLoaded(worldId, cell);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnCellUnloaded(int32_t cellX, int32_t cellY)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnCellUnloaded(worldId, cellX, cellY);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnRenderConfigChanged(const VegetationWindConfig &wind, const VegetationRenderConfig &config)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnRenderConfigChanged(worldId, wind, config);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnInteractorsUpdated(const std::vector<VegetationInteractor> &interactors)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnInteractorsUpdated(worldId, interactors);
            }
        }
    }

} // namespace sky::vegetation
