//
// Created on 2026/12/22.
//

#include <vegetation/adaptor/VegetationRenderFeature.h>

#include "VegetationCullPass.h"
#include "VegetationPass.h"
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <core/logger/Logger.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

static const char *TAG = "VegetationRender";

namespace sky::vegetation {
    namespace {
        constexpr uint32_t kMaxPayloadCells     = 4096u;
        constexpr uint32_t kMaxInstancesPerCell = 65536u;
        constexpr aurora::SceneExtensionTypeId kVegetationViewStageSlotId =
            aurora::MakeSceneExtensionTypeId("sky::vegetation::VegetationViewStageState");

        bool IsFiniteVec3(const Vector3 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        bool IsFiniteVec4(const Vector4 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        std::optional<aurora::RendererError> ValidateVegetationSnapshot(const VegetationRenderSnapshot &snapshot)
        {
            if (!snapshot.worldId) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload requires valid world"};
            }
            if (!std::isfinite(snapshot.timeSeconds)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload time must be finite"};
            }
            if (!IsFiniteVec3(snapshot.wind.direction) || !std::isfinite(snapshot.wind.strength) || !std::isfinite(snapshot.wind.gustFrequency) ||
                !std::isfinite(snapshot.wind.turbulenceScale) || !std::isfinite(snapshot.wind.bendStiffness)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation wind parameters must be finite"};
            }
            if (!std::isfinite(snapshot.config.nearTierDistance) || !std::isfinite(snapshot.config.farTierDistance) ||
                !std::isfinite(snapshot.config.maxDrawDistance) || !std::isfinite(snapshot.config.fadeWidth) ||
                !std::isfinite(snapshot.config.maxVegetationHeight)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation render config distances must be finite"};
            }
            for (const auto &st : snapshot.config.styles) {
                if (!IsFiniteVec4(st.baseColor) || !IsFiniteVec4(st.tipColor) || !std::isfinite(st.width) || !std::isfinite(st.height) ||
                    !std::isfinite(st.densityWeight) || !std::isfinite(st.reserved)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation style parameters must be finite"};
                }
            }
            for (const auto &act : snapshot.interactors) {
                if (!IsFiniteVec3(act.position) || !std::isfinite(act.radius) || !std::isfinite(act.strength)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation interactor parameters must be finite"};
                }
            }
            if (snapshot.addedOrUpdated.size() > kMaxPayloadCells || snapshot.removed.size() > kMaxPayloadCells) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload exceeds cell budget"};
            }
            for (const auto &cell : snapshot.addedOrUpdated) {
                if (cell.instances.size() > kMaxInstancesPerCell) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation cell exceeds instance cap"};
                }
                if (!IsFiniteVec3(cell.bounds.min) || !IsFiniteVec3(cell.bounds.max) || !std::isfinite(cell.densityScale)) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation cell metadata must be finite"};
                }
            }
            return {};
        }

        uint64_t NextBufferCapacity(uint64_t needed, uint64_t minCap) noexcept
        {
            uint64_t cap = std::max(needed, minCap);
            cap          = (cap + 255u) & ~uint64_t{255u};
            return cap;
        }
    } // namespace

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

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeVegetationViewportUnbind(aurora::ViewportId output)
    {
        if (!output.IsValid()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation unbind payload requires valid output"};
        }
        auto holder            = std::make_shared<VegetationFrameSnapshot>();
        holder->unbindViewport = true;
        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("vegetation");
        payload.outputs  = {output};
        payload.snapshot = std::move(holder);
        return payload;
    }

    std::variant<aurora::RendererError, const VegetationRenderSnapshot *>
    DecodeVegetationRenderPayload(const aurora::FrameExtensionPayload &payload)
    {
        if (payload.feature != Name("vegetation")) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Unexpected vegetation payload feature name"};
        }
        if (payload.outputs.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload requires an output"};
        }
        for (const auto &out : payload.outputs) {
            if (!out.IsValid()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Vegetation payload contains an invalid output"};
            }
        }
        if (!payload.snapshot) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation payload requires a typed snapshot"};
        }
        if (!payload.bytes.empty()) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET,
                                         "Vegetation snapshot payload must not carry trailing wire bytes"};
        }
        const auto *typed = aurora::CastExtensionSnapshot<VegetationFrameSnapshot>(payload.snapshot);
        if (!typed) {
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Vegetation snapshot type mismatch"};
        }
        if (typed->unbindViewport) {
            if (typed->data.worldId || !typed->data.addedOrUpdated.empty() || !typed->data.removed.empty() || !typed->data.interactors.empty()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT,
                                             "Vegetation unbind payload must carry empty world data"};
            }
            return &typed->data;
        }
        if (const auto err = ValidateVegetationSnapshot(typed->data)) {
            return *err;
        }
        return &typed->data;
    }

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

    VegetationRenderFeature::~VegetationRenderFeature() = default;

    bool VegetationRenderFeature::WantsBuildWithoutPayload(aurora::ViewportId output) const noexcept
    {
        const auto worldId = viewportTracker.FindWorld(output);
        if (!worldId) {
            return false;
        }
        const auto wIt = worlds.find(*worldId);
        return wIt != worlds.end() && wIt->second.cells.GetResidentCellCount() > 0u;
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
        const bool gpuCullReady = (cullResetShader.IsValid() && cullPopulateShader.IsValid()) || gpuCullUnavailable;
        if (foliageShader.IsValid() && depthShader.IsValid() && (!needGpuCull || gpuCullReady)) {
            return aurora::FrameOperationComplete{};
        }

        aurora::ShaderTechnique foliageTech{};
        foliageTech.vertex   = {.relativePath = "vegetation/VegetationFoliage.slang", .entry = "VSMain"};
        foliageTech.fragment = {.relativePath = "vegetation/VegetationFoliage.slang", .entry = "FSMain"};
        aurora::ShaderTechnique depthTech{};
        depthTech.vertex   = {.relativePath = "vegetation/VegetationFoliage.slang", .entry = "VSMain"};
        depthTech.fragment = {.relativePath = "vegetation/VegetationFoliage.slang", .entry = "FSDepth"};

        const std::array<aurora::ShaderBatchEntry, 2> rasterBatch = {{
            {foliageTech, &foliageShader, true},
            {depthTech, &depthShader, true},
        }};
        if (const auto res = aurora::PrepareShaderBatch(context, files, rasterBatch);
            std::holds_alternative<aurora::FrameError>(res)) {
            return res;
        }

        if (needGpuCull && !gpuCullUnavailable && (!cullResetShader.IsValid() || !cullPopulateShader.IsValid())) {
            if (cullResetShader.IsValid()) {
                (void)context.DestroyShader(cullResetShader);
                cullResetShader = {};
            }
            if (cullPopulateShader.IsValid()) {
                (void)context.DestroyShader(cullPopulateShader);
                cullPopulateShader = {};
            }
            aurora::ShaderTechnique resetTech{};
            resetTech.compute = {.relativePath = "vegetation/VegetationCull.slang", .entry = "CSResetVegetationArgs"};
            aurora::ShaderTechnique populateTech{};
            populateTech.compute = {.relativePath = "vegetation/VegetationCull.slang", .entry = "CSPopulateAndCullVegetation"};

            const std::array<aurora::ShaderBatchEntry, 2> cullBatch = {{
                {resetTech, &cullResetShader, true},
                {populateTech, &cullPopulateShader, true},
            }};
            if (const auto res = aurora::PrepareShaderBatch(context, files, cullBatch);
                const auto *err = std::get_if<aurora::FrameError>(&res)) {
                LOG_W(TAG, "Vegetation GPU cull shaders unavailable (%s); falling back to CPU culling", err->message.c_str());
                gpuCullUnavailable = true;
            }
        }
        return aurora::FrameOperationComplete{};
    }

    bool VegetationRenderFeature::HasCachedTierMeshes() const noexcept
    {
        return !cachedNearMesh.vertices.empty() && !cachedNearMesh.indices.empty() && !cachedFarMesh.vertices.empty() &&
               !cachedFarMesh.indices.empty();
    }

    void VegetationRenderFeature::ResetTierMeshes()
    {
        nearVertexBuffer.Reset();
        nearIndexBuffer.Reset();
        farVertexBuffer.Reset();
        farIndexBuffer.Reset();
        nearIndexCount = 0u;
        farIndexCount  = 0u;
        cachedNearMesh = {};
        cachedFarMesh  = {};
    }

    void VegetationRenderFeature::PrepareTierMeshData()
    {
        if (HasCachedTierMeshes()) {
            return;
        }
        cachedNearMesh = BuildNearFoliageTuftMesh();
        cachedFarMesh  = BuildFarBillboardPatchMesh();
        nearIndexCount = static_cast<uint32_t>(cachedNearMesh.indices.size());
        farIndexCount  = static_cast<uint32_t>(cachedFarMesh.indices.size());
        nearVertexBuffer.MarkDirty();
        nearIndexBuffer.MarkDirty();
        farVertexBuffer.MarkDirty();
        farIndexBuffer.MarkDirty();
    }

    aurora::FrameOperationResult VegetationRenderFeature::EnsureTierMeshesUploaded(aurora::FrameGraphBuildContext &context,
                                                                                   aurora::GraphBufferHandle      &outNearVb,
                                                                                   aurora::GraphBufferHandle      &outNearIb,
                                                                                   aurora::GraphBufferHandle      &outFarVb,
                                                                                   aurora::GraphBufferHandle      &outFarIb)
    {
        auto uploadOne = [&](aurora::StagedPersistentBuffer &buf, std::span<const std::byte> data, aurora::BufferUsageFlags usage,
                             const char *debugName, const char *copyLabel,
                             aurora::GraphBufferHandle &outHandle) -> aurora::FrameOperationResult {
            aurora::StagedPersistentBuffer::UploadDesc desc{};
            desc.usage       = usage;
            desc.finalState  = aurora::CopyBufferState::COMMON;
            desc.minCapacity = 256u;
            desc.debugName   = debugName;
            desc.copyLabel   = copyLabel;
            auto res         = buf.EnsureUploaded(context, data, desc);
            if (const auto *err = std::get_if<aurora::FrameError>(&res)) {
                return *err;
            }
            outHandle = std::get<aurora::GraphBufferHandle>(res);
            return aurora::FrameOperationComplete{};
        };
        if (const auto r = uploadOne(nearVertexBuffer, std::as_bytes(std::span{cachedNearMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX,
                                     "vegetation.near_vb", "vegetation.upload.near_vb", outNearVb);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = uploadOne(nearIndexBuffer, std::as_bytes(std::span{cachedNearMesh.indices}), aurora::BufferUsageFlagBit::INDEX,
                                     "vegetation.near_ib", "vegetation.upload.near_ib", outNearIb);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = uploadOne(farVertexBuffer, std::as_bytes(std::span{cachedFarMesh.vertices}), aurora::BufferUsageFlagBit::VERTEX,
                                     "vegetation.far_vb", "vegetation.upload.far_vb", outFarVb);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = uploadOne(farIndexBuffer, std::as_bytes(std::span{cachedFarMesh.indices}), aurora::BufferUsageFlagBit::INDEX,
                                     "vegetation.far_ib", "vegetation.upload.far_ib", outFarIb);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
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
        uint32_t totalCells       = 0u;
        uint32_t totalInstances   = 0u;
        for (const auto &[id, w] : worlds) {
            totalCells += w.cells.GetResidentCellCount();
            totalInstances += w.cells.GetResidentInstanceCount();
        }
        stats.residentCells     = totalCells;
        stats.residentInstances = totalInstances;
    }

    aurora::FrameOperationResult VegetationRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        bool anyVegetation = false;
        bool needGpuCull   = false;
        struct DecodedExt {
            const VegetationRenderSnapshot        *snap    = nullptr;
            const std::vector<aurora::ViewportId> *outputs = nullptr;
        };
        std::vector<DecodedExt>         decodedSnapshots;
        std::vector<aurora::ViewportId> unbindOutputs;

        for (const auto &ext : context.GetInputs().prepared->extensions) {
            if (ext.feature != GetName()) {
                continue;
            }
            auto decoded = DecodeVegetationRenderPayload(ext);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            const auto *snap = std::get<const VegetationRenderSnapshot *>(decoded);
            if (!snap->worldId) {
                for (const auto &out : ext.outputs) {
                    if (out.IsValid()) {
                        unbindOutputs.push_back(out);
                    }
                }
                continue;
            }
            anyVegetation = true;
            if (snap->config.preferGpuDriven) {
                needGpuCull = true;
            }
            decodedSnapshots.push_back({snap, &ext.outputs});
        }

        viewportTracker.SyncPreparedViews(context.GetInputs().prepared->views, unbindOutputs, [&](const Uuid &worldId) {
            const auto wIt = worlds.find(worldId);
            return wIt != worlds.end() && wIt->second.cells.GetResidentCellCount() > 0u;
        });

        bool hasResidentWorld = false;
        for (const auto &[wid, w] : worlds) {
            if (w.cells.GetResidentCellCount() > 0u) {
                hasResidentWorld = true;
                if (w.config.preferGpuDriven) {
                    needGpuCull = true;
                }
            }
        }
        if (!anyVegetation && !hasResidentWorld) {
            stats.residentCells     = 0u;
            stats.residentInstances = 0u;
            ResetTierMeshes();
            return aurora::FrameOperationComplete{};
        }

        if (const auto r = EnsureShaders(context, needGpuCull); std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        for (const auto &entry : decodedSnapshots) {
            auto &world = worlds[entry.snap->worldId];
            ApplySnapshot(world, *entry.snap);
            if (world.cells.GetResidentCellCount() > 0u) {
                for (const auto &out : *entry.outputs) {
                    viewportTracker.BindViewport(out, entry.snap->worldId);
                }
            } else {
                viewportTracker.UnbindWorld(entry.snap->worldId);
                worlds.erase(entry.snap->worldId);
            }
        }

        uint32_t totalCells     = 0u;
        uint32_t totalInstances = 0u;
        for (const auto &[wid, w] : worlds) {
            totalCells += w.cells.GetResidentCellCount();
            totalInstances += w.cells.GetResidentInstanceCount();
        }
        stats.residentCells     = totalCells;
        stats.residentInstances = totalInstances;
        if (totalCells == 0u) {
            ResetTierMeshes();
            return aurora::FrameOperationComplete{};
        }
        PrepareTierMeshData();
        return aurora::FrameOperationComplete{};
    }

    std::variant<aurora::FrameError, std::shared_ptr<VegetationRenderFeature::ViewStageState>>
    VegetationRenderFeature::BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                                 const aurora::SceneStageViewContext &viewStage,
                                                 const aurora::FrameExtensionPayload &payload)
    {
        viewportTracker.ObserveView(viewStage.view.id, viewStage.view.view.output, viewStage.view.view.scene);

        Uuid                            worldId;
        const VegetationRenderSnapshot *snap = nullptr;
        if (payload.snapshot || !payload.bytes.empty()) {
            auto decoded = DecodeVegetationRenderPayload(payload);
            if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
            }
            snap = std::get<const VegetationRenderSnapshot *>(decoded);
            if (!snap->worldId) {
                return std::shared_ptr<ViewStageState>{};
            }
            worldId           = snap->worldId;
            const auto wCheck = worlds.find(worldId);
            if (wCheck != worlds.end() && wCheck->second.cells.GetResidentCellCount() > 0u) {
                viewportTracker.BindViewport(viewStage.view.view.output, worldId);
            }
        } else {
            const auto boundWorld = viewportTracker.FindWorld(viewStage.view.view.output);
            if (!boundWorld) {
                return std::shared_ptr<ViewStageState>{};
            }
            worldId = *boundWorld;
        }
        auto wIter = worlds.find(worldId);
        if (wIter == worlds.end() || wIter->second.cells.GetResidentCellCount() == 0u) {
            return std::shared_ptr<ViewStageState>{};
        }
        if (!foliageShader.IsValid()) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation shaders are unavailable"};
        }
        if (!HasCachedTierMeshes()) {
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

        aurora::GraphBufferHandle nearVertexHandle{};
        aurora::GraphBufferHandle nearIndexHandle{};
        aurora::GraphBufferHandle farVertexHandle{};
        aurora::GraphBufferHandle farIndexHandle{};
        if (const auto r = EnsureTierMeshesUploaded(context, nearVertexHandle, nearIndexHandle, farVertexHandle, farIndexHandle);
            const auto *err = std::get_if<aurora::FrameError>(&r)) {
            return *err;
        }

        const bool useGpuPath = world.config.preferGpuDriven && cullResetShader.IsValid() && cullPopulateShader.IsValid();

        const float preparedTime = context.GetInputs().prepared ? static_cast<float>(context.GetInputs().prepared->timeSeconds) : 0.f;
        const float timeSeconds  = (preparedTime != 0.f || !snap) ? preparedTime : snap->timeSeconds;

        auto state              = std::make_shared<ViewStageState>();
        state->worldId          = worldId;
        state->timeSeconds      = timeSeconds;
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

        viewStage.SetSlot(kVegetationViewStageSlotId, state);
        return state;
    }

    aurora::FrameOperationResult VegetationRenderFeature::BuildShadowStage(aurora::FrameGraphBuildContext      &context,
                                                                           const aurora::SceneStageViewContext &viewStage,
                                                                           const aurora::FrameExtensionPayload &payload)
    {
        if (viewStage.shadow.atlas.graph == 0 || viewStage.shadow.cascadeCount == 0u || viewStage.shadow.resolution == 0u ||
            !depthShader.IsValid() || !HasCachedTierMeshes()) {
            return aurora::FrameOperationComplete{};
        }
        auto                      state = viewStage.GetSlot<ViewStageState>(kVegetationViewStageSlotId);
        Uuid                      worldId;
        float                     timeSeconds = 0.f;
        aurora::GraphBufferHandle nearVbHandle{};
        aurora::GraphBufferHandle nearIbHandle{};
        if (state) {
            worldId      = state->worldId;
            timeSeconds  = state->timeSeconds;
            nearVbHandle = state->nearVertexHandle;
            nearIbHandle = state->nearIndexHandle;
        } else {
            const float preparedTime = context.GetInputs().prepared ? static_cast<float>(context.GetInputs().prepared->timeSeconds) : 0.f;
            if (payload.snapshot || !payload.bytes.empty()) {
                auto decoded = DecodeVegetationRenderPayload(payload);
                if (const auto *err = std::get_if<aurora::RendererError>(&decoded)) {
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, err->message};
                }
                const auto *snap = std::get<const VegetationRenderSnapshot *>(decoded);
                if (!snap->worldId) {
                    return aurora::FrameOperationComplete{};
                }
                worldId     = snap->worldId;
                timeSeconds = (preparedTime != 0.f) ? preparedTime : snap->timeSeconds;
            } else {
                const auto boundWorld = viewportTracker.FindWorld(viewStage.view.view.output);
                if (!boundWorld) {
                    return aurora::FrameOperationComplete{};
                }
                worldId     = *boundWorld;
                timeSeconds = preparedTime;
            }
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
            aurora::GraphBufferHandle farVbHandle{};
            aurora::GraphBufferHandle farIbHandle{};
            if (const auto r = EnsureTierMeshesUploaded(context, nearVbHandle, nearIbHandle, farVbHandle, farIbHandle);
                std::holds_alternative<aurora::FrameError>(r)) {
                return r;
            }
        }

        auto upShadow = context.Upload(std::as_bytes(std::span{shadowInstances}), aurora::BufferUsageFlagBit::STORAGE);
        if (const auto *err = std::get_if<aurora::FrameError>(&upShadow)) {
            return *err;
        }
        const auto     shadowRange  = std::get<aurora::RasterBufferRange>(upShadow);
        const uint32_t shadowCount  = static_cast<uint32_t>(shadowInstances.size());
        const uint32_t actorCount   = static_cast<uint32_t>(std::min<size_t>(world.interactors.size(), kMaxVegetationInteractors));
        const uint32_t cascadeCount = std::min<uint32_t>(viewStage.shadow.cascadeCount,
                                                         static_cast<uint32_t>(viewStage.shadow.cascadeProjections.size()));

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
        params.exposure        = {1.f, 1.f, 0.f, 0.f};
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
            auto cascadeFrustum      = ExtractVegetationFrustumPlanes(viewStage.shadow.cascadeProjections[cascade]);
            // Omit near plane so upstream off-frustum shadow casters are not culled (vertex shader pancakes z >= 0).
            cascadeFrustum.planes[4] = Vector4(0.f, 0.f, 0.f, 1.f);
            if (!AabbIntersectsVegetationFrustum(cascadeFrustum, shadowMin, shadowMax)) {
                continue;
            }
            params.viewProjection = viewStage.shadow.cascadeProjections[cascade];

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
            draw.scissor  = {{0, 0}, {viewStage.shadow.resolution, viewStage.shadow.resolution}};
            draw.cullMode = aurora::CullModeFlagBits::NONE;
            draw.depth    = {true, true, aurora::CompareOp::LESS_OR_EQUAL};
            draw.vertices.push_back(aurora::RasterVertexStream{
                .range  = {nearVbHandle, 0u, nearVertexBuffer.ValidBytes()},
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
                .range   = {nearIbHandle, 0u, nearIndexBuffer.ValidBytes()},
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
                .image    = viewStage.shadow.atlas,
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
        if (!precomputed) {
            precomputed = viewStage.GetSlot<ViewStageState>(kVegetationViewStageSlotId);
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
        if (!viewStage.depth.graph || !foliageShader.IsValid()) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Vegetation scene attachments or shaders are unavailable"};
        }

        const auto wIter = worlds.find(precomputed->worldId);
        if (wIter == worlds.end()) {
            return aurora::FrameOperationComplete{};
        }
        const auto   &world     = wIter->second;
        const Vector3 cameraPos = viewStage.view.view.cameraPosition;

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

        shared::VegetationPassParams baseParams{};
        baseParams.viewProjection  = viewStage.jitteredViewProjection;
        baseParams.cameraPosition  = {cameraPos.x, cameraPos.y, cameraPos.z, precomputed->timeSeconds};
        baseParams.windDirStrength = {world.wind.direction.x, world.wind.direction.y, world.wind.direction.z, world.wind.strength};
        baseParams.windParams      = {world.wind.gustFrequency, world.wind.turbulenceScale, world.wind.bendStiffness, 0.f};
        baseParams.tierParams      = {world.config.nearTierDistance, world.config.farTierDistance, world.config.maxDrawDistance,
                                      world.config.fadeWidth};
        baseParams.sunDirection    = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
        baseParams.sunColor        = {sunColor.x, sunColor.y, sunColor.z, ambientInt};
        baseParams.medium          = {suppressInlineFog ? 0.f : fog.extinction, fog.baseHeight,
                                      fog.scaleHeight > 1e-4f ? (1.f / fog.scaleHeight) : 0.f, fog.maxDistance};

        const uint32_t actorCount = static_cast<uint32_t>(std::min<size_t>(world.interactors.size(), kMaxVegetationInteractors));
        baseParams.mediumColor    = {fog.color.x, fog.color.y, fog.color.z, static_cast<float>(actorCount)};
        baseParams.exposure       = {viewStage.preExposure, viewStage.invPreExposure, 0.f, 0.f};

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

        if (const auto r = appendTierDraw(precomputed->nearVertexHandle, nearVertexBuffer.ValidBytes(), precomputed->nearIndexHandle,
                                          nearIndexBuffer.ValidBytes(), nearIndexCount, precomputed->nearVisibleRange, precomputed->nearIndirect,
                                          precomputed->directNearCount, 0.f);
            std::holds_alternative<aurora::FrameError>(r)) {
            return r;
        }
        if (const auto r = appendTierDraw(precomputed->farVertexHandle, farVertexBuffer.ValidBytes(), precomputed->farIndexHandle,
                                          farIndexBuffer.ValidBytes(), farIndexCount, precomputed->farVisibleRange, precomputed->farIndirect,
                                          precomputed->directFarCount, 1.f);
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

    void VegetationRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        nearVertexBuffer.OnFrameCommitted(sequence);
        nearIndexBuffer.OnFrameCommitted(sequence);
        farVertexBuffer.OnFrameCommitted(sequence);
        farIndexBuffer.OnFrameCommitted(sequence);
    }

    void VegetationRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        nearVertexBuffer.OnFrameDiscarded(sequence);
        nearIndexBuffer.OnFrameDiscarded(sequence);
        farVertexBuffer.OnFrameDiscarded(sequence);
        farIndexBuffer.OnFrameDiscarded(sequence);
    }

    void VegetationRenderFeature::OnViewDestroyed(aurora::ViewId view)
    {
        viewportTracker.OnViewDestroyed(view);
    }

    void VegetationRenderFeature::OnSceneDestroyed(aurora::SceneId scene)
    {
        viewportTracker.OnSceneDestroyed(scene);
    }

    void VegetationRenderFeature::OnRetired()
    {
        foliageShader      = {};
        depthShader        = {};
        cullResetShader    = {};
        cullPopulateShader = {};
        ResetTierMeshes();
        worlds.clear();
        viewportTracker.Reset();
        stats              = {};
        gpuCullUnavailable = false;
    }

} // namespace sky::vegetation
