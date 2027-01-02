#include <particle/render/ParticleRenderFeature.h>

#include "GpuParticleSimulator.h"
#include "MeshRendererBackend.h"
#include "RibbonRendererBackend.h"
#include "SpriteRendererBackend.h"
#include <aurora/pipeline/SceneBlackboard.h>
#include <particle/ParticleState.h>
#include <particle/render/ParticleRenderPayload.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace sky::particle {
    namespace {
        constexpr aurora::SceneExtensionTypeId kParticleViewStageSlotId = aurora::MakeSceneExtensionTypeId("sky::particle::ParticleViewStageState");
    }

    struct ParticleRenderFeature::ViewStageState {
        struct PayloadBatch {
            const aurora::FrameExtensionPayload   *payload = nullptr;
            std::vector<DecodedGpuEmitterRecord>   gpuRecords;
            std::vector<ParticleRenderDataBinding> gpuBindings;
        };
        std::vector<PayloadBatch> batches;
    };

    ParticleRenderFeature::ParticleRenderFeature(aurora::ShaderResources resources)
        : files(std::move(resources)), gpuSimulator(std::make_unique<GpuParticleSimulator>())
    {
        backends[static_cast<size_t>(ParticleRendererType::SPRITE)] = std::make_unique<SpriteRendererBackend>();
        backends[static_cast<size_t>(ParticleRendererType::RIBBON)] = std::make_unique<RibbonRendererBackend>();
        backends[static_cast<size_t>(ParticleRendererType::MESH)]   = std::make_unique<MeshRendererBackend>();
    }

    ParticleRenderFeature::~ParticleRenderFeature() = default;

    std::optional<aurora::RendererError> ParticleRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        if (payload.feature != GetName())
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid particle render payload"};
        return ValidateParticleRenderPayload(payload);
    }

    aurora::FrameOperationResult ParticleRenderFeature::Prepare(aurora::FrameFeaturePrepareContext &context)
    {
        return OnPrepare(context);
    }

    aurora::FrameOperationResult ParticleRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        // Always prepare reactive variants alongside color variants (no foreign payload scanning).
        for (auto &backend : backends) {
            if (!backend)
                continue;
            if (const auto r = backend->Prepare(context, files, true); std::holds_alternative<aurora::FrameError>(r))
                return r;
        }

        // Gather all GPU emitter records in this frame's payloads to allocate persistent RHI buffers during Prepare.
        std::vector<DecodedGpuEmitterRecord> gpuRecords;
        for (const auto &ext : context.GetInputs().prepared->extensions) {
            if (ext.feature != GetName())
                continue;
            ParticleRenderPayloadReader reader(ext);
            DecodedCpuEmitterRecord     cpuSkip;
            while (reader.NextCpu(cpuSkip)) {
            }
            DecodedGpuEmitterRecord gpuRec;
            while (reader.NextGpu(gpuRec))
                gpuRecords.push_back(std::move(gpuRec));
        }

        if (gpuSimulator) {
            if (const auto r = gpuSimulator->Prepare(context, files, gpuRecords); std::holds_alternative<aurora::FrameError>(r))
                return r;
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult ParticleRenderFeature::BuildPreViewCompute(aurora::FrameGraphBuildContext      &context,
                                                                            const aurora::SceneStageViewContext &viewStage,
                                                                            const aurora::FrameExtensionPayload &payload)
    {
        if (!gpuSimulator)
            return aurora::FrameOperationComplete{};

        ParticleRenderPayloadReader reader(payload);
        DecodedCpuEmitterRecord     cpuSkip;
        while (reader.NextCpu(cpuSkip)) {
        }
        std::vector<DecodedGpuEmitterRecord> gpuRecords;
        DecodedGpuEmitterRecord              gpuRec;
        while (reader.NextGpu(gpuRec)) {
            if (gpuRec.renderers.empty() && gpuRec.frameHeader.eventTriggerMask == 0u)
                continue;
            gpuRecords.push_back(std::move(gpuRec));
        }
        if (gpuRecords.empty())
            return aurora::FrameOperationComplete{};

        std::vector<ParticleRenderDataBinding> gpuBindings;
        if (const auto simRes = gpuSimulator->SimulateAndBindBatch(context, gpuRecords, gpuBindings);
            std::holds_alternative<aurora::FrameError>(simRes))
            return simRes;

        if (auto *bb = aurora::BlackboardFromStageContext(viewStage)) {
            auto existing = bb->GetSlot<ViewStageState>(kParticleViewStageSlotId);
            auto next     = existing ? std::make_shared<ViewStageState>(*existing) : std::make_shared<ViewStageState>();
            next->batches.push_back({&payload, std::move(gpuRecords), std::move(gpuBindings)});
            bb->SetSlot(kParticleViewStageSlotId, std::move(next));
        }
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult ParticleRenderFeature::BuildTransparentStage(aurora::FrameGraphBuildContext      &context,
                                                                              const aurora::SceneStageViewContext &viewStage,
                                                                              const aurora::FrameExtensionPayload &payload)
    {
        const auto target = context.GetOutput(viewStage.view.view.output);
        if (!target || !viewStage.depth.graph)
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Particle scene attachments are unavailable"};

        aurora::FrameRasterPass colorPass;
        colorPass.profileLabel = "particle.render";
        colorPass.color        = viewStage.color;
        colorPass.load         = aurora::LoadOp::LOAD;
        colorPass.store        = aurora::StoreOp::STORE;
        colorPass.depth        = aurora::RasterDepthAttachment{
                   .image = viewStage.depth, .load = aurora::LoadOp::LOAD, .store = aurora::StoreOp::STORE, .clear = 1.f, .readOnly = true};

        aurora::FrameRasterPass reactivePass;
        reactivePass.color        = viewStage.temporalResponse;
        reactivePass.load         = aurora::LoadOp::LOAD;
        reactivePass.depth        = colorPass.depth;
        reactivePass.profileLabel = "particle.tsaa.reactive";

        // Shared 4-byte dummy alive-index buffer for CPU emitters (useIndirection == false).
        std::optional<aurora::RasterBufferRange> dummyIndexRange;
        const auto                               ensureDummyIndex = [&]() -> std::variant<aurora::FrameError, aurora::RasterBufferRange> {
            if (!dummyIndexRange) {
                static constexpr uint32_t kZero = 0u;
                const auto                up = context.Upload(std::as_bytes(std::span{&kZero, 1}), aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *e = std::get_if<aurora::FrameError>(&up))
                    return *e;
                dummyIndexRange = std::get<aurora::RasterBufferRange>(up);
            }
            return *dummyIndexRange;
        };

        const auto dispatchRenderers = [&](const ParticleRenderDataBinding            &binding,
                                           const std::vector<ParticleDecodedRenderer> &renderers) -> aurora::FrameOperationResult {
            for (const auto &r : renderers) {
                const size_t idx = static_cast<size_t>(r.type);
                if (idx >= backends.size() || !backends[idx])
                    continue;
                if (const auto res = backends[idx]->EncodeDraw(context, viewStage, payload, binding, r, colorPass, reactivePass);
                    std::holds_alternative<aurora::FrameError>(res))
                    return res;
            }
            return aurora::FrameOperationComplete{};
        };

        ParticleRenderPayloadReader reader(payload);

        // 1. CPU-simulated emitters: upload dense ParticleState[] SSBO directly into unified ParticleRenderDataBinding.
        std::vector<ParticleState> cpuStateCopy;
        DecodedCpuEmitterRecord    cpuRec;
        while (reader.NextCpu(cpuRec)) {
            if (cpuRec.stateCount == 0u || cpuRec.renderers.empty())
                continue;
            const auto uploadedStates = context.Upload(cpuRec.stateBytes, aurora::BufferUsageFlagBit::STORAGE);
            if (const auto *e = std::get_if<aurora::FrameError>(&uploadedStates))
                return *e;
            const auto dummyIdx = ensureDummyIndex();
            if (const auto *e = std::get_if<aurora::FrameError>(&dummyIdx))
                return *e;

            const bool needsCpuStates =
                std::any_of(cpuRec.renderers.begin(), cpuRec.renderers.end(), [](const auto &r) { return r.type == ParticleRendererType::RIBBON; });
            cpuStateCopy.clear();
            if (needsCpuStates) {
                cpuStateCopy.resize(cpuRec.stateCount);
                std::memcpy(cpuStateCopy.data(), cpuRec.stateBytes.data(), static_cast<size_t>(cpuRec.stateCount) * sizeof(ParticleState));
            }

            ParticleRenderDataBinding binding;
            binding.instanceId       = cpuRec.instanceId;
            binding.worldRevision    = reader.WorldRevision();
            binding.elapsedTime      = cpuRec.elapsedTime;
            binding.stateBuffer      = std::get<aurora::RasterBufferRange>(uploadedStates);
            binding.aliveIndexBuffer = std::get<aurora::RasterBufferRange>(dummyIdx);
            binding.cpuStates        = cpuStateCopy;
            binding.useIndirection   = false;
            binding.directCount      = cpuRec.stateCount;
            binding.emitterToWorld   = cpuRec.emitterToWorld;
            binding.simSpace         = cpuRec.simSpace;
            binding.subUvColumns     = cpuRec.subUvColumns;
            binding.subUvRows        = cpuRec.subUvRows;

            if (const auto res = dispatchRenderers(binding, cpuRec.renderers); std::holds_alternative<aurora::FrameError>(res))
                return res;
        }

        // 2. GPU-simulated emitters: consume precomputed PRE_VIEW_COMPUTE batch (or run on demand for standalone callers).
        const ViewStageState::PayloadBatch   *precomputedBatch = nullptr;
        std::shared_ptr<const ViewStageState> stageState;
        if (const auto *bb = aurora::BlackboardFromStageContext(viewStage)) {
            stageState = bb->GetSlot<ViewStageState>(kParticleViewStageSlotId);
            if (stageState) {
                for (const auto &batch : stageState->batches) {
                    if (batch.payload == &payload) {
                        precomputedBatch = &batch;
                        break;
                    }
                }
            }
        }
        if (precomputedBatch) {
            for (size_t i = 0u; i < precomputedBatch->gpuRecords.size() && i < precomputedBatch->gpuBindings.size(); ++i) {
                if (!precomputedBatch->gpuRecords[i].renderers.empty()) {
                    if (const auto res = dispatchRenderers(precomputedBatch->gpuBindings[i], precomputedBatch->gpuRecords[i].renderers);
                        std::holds_alternative<aurora::FrameError>(res))
                        return res;
                }
            }
        } else {
            std::vector<DecodedGpuEmitterRecord> gpuRecords;
            DecodedGpuEmitterRecord              gpuRec;
            while (reader.NextGpu(gpuRec)) {
                if (gpuRec.renderers.empty() && gpuRec.frameHeader.eventTriggerMask == 0u)
                    continue;
                gpuRecords.push_back(std::move(gpuRec));
            }
            if (gpuSimulator && !gpuRecords.empty()) {
                std::vector<ParticleRenderDataBinding> gpuBindings;
                if (const auto simRes = gpuSimulator->SimulateAndBindBatch(context, gpuRecords, gpuBindings);
                    std::holds_alternative<aurora::FrameError>(simRes))
                    return simRes;
                for (size_t i = 0u; i < gpuRecords.size() && i < gpuBindings.size(); ++i) {
                    if (!gpuRecords[i].renderers.empty()) {
                        if (const auto res = dispatchRenderers(gpuBindings[i], gpuRecords[i].renderers);
                            std::holds_alternative<aurora::FrameError>(res))
                            return res;
                    }
                }
            }
        }

        if (colorPass.draws.empty())
            return aurora::FrameOperationComplete{};
        if (const auto rendered = context.Raster(std::move(colorPass)); std::holds_alternative<aurora::FrameError>(rendered))
            return rendered;
        return viewStage.temporalResponse.graph ? context.Raster(std::move(reactivePass))
                                                : aurora::FrameOperationResult{aurora::FrameOperationComplete{}};
    }

    aurora::FrameOperationResult ParticleRenderFeature::OnBuildStage(aurora::RenderStage                  stage,
                                                                     aurora::FrameGraphBuildContext      &context,
                                                                     const aurora::SceneStageViewContext &viewStage,
                                                                     const aurora::FrameExtensionPayload &payload)
    {
        if (stage == aurora::RenderStage::PRE_VIEW_COMPUTE)
            return BuildPreViewCompute(context, viewStage, payload);
        if (stage == aurora::RenderStage::TRANSPARENT)
            return BuildTransparentStage(context, viewStage, payload);
        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult ParticleRenderFeature::Build(aurora::FrameGraphBuildContext        &context,
                                                              const aurora::SceneRenderStageContext &stage,
                                                              const aurora::FrameExtensionPayload   &payload)
    {
        const aurora::SceneStageViewContext viewStage{
            .view                  = stage.view,
            .color                 = stage.color,
            .depth                 = stage.depth,
            .stableDepth           = stage.depth,
            .temporalResponse      = stage.temporalResponse,
            .extent                = stage.extent,
            .reverseDepth          = stage.view.view.depthMode == aurora::RenderDepthMode::REVERSE,
            .blackboard            = stage.blackboard,
            .preExposure           = stage.preExposure,
            .invPreExposure        = stage.invPreExposure,
            .sceneMediumPassActive = stage.sceneMediumPassActive,
        };
        return BuildTransparentStage(context, viewStage, payload);
    }

    void ParticleRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        if (gpuSimulator)
            gpuSimulator->OnFrameCommitted(sequence);
        for (auto &backend : backends) {
            if (backend)
                backend->OnFrameCommitted(sequence);
        }
    }

    void ParticleRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        if (gpuSimulator)
            gpuSimulator->OnFrameDiscarded(sequence);
        for (auto &backend : backends) {
            if (backend)
                backend->OnFrameDiscarded(sequence);
        }
    }

    void ParticleRenderFeature::OnRetired()
    {
        for (auto &backend : backends) {
            if (backend)
                backend->OnRetired();
        }
        if (gpuSimulator)
            gpuSimulator->OnRetired();
    }

} // namespace sky::particle
