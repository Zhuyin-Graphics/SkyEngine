#include "VulkanGraphCompiler.h"

#include "VulkanFrameContext.h"
#include "VulkanRenderPassCache.h"
#include <VulkanDevice.h>
#include <rdg/VulkanRenderBackend.h>

namespace sky::aurora {
    VulkanGraphCompiler::VulkanGraphCompiler(VulkanDevice &device, bool dynamicRendering, bool bindlessEnabled)
        : device(device), dynamicRendering(dynamicRendering), bindlessEnabled(bindlessEnabled)
    {
    }

    VulkanGraphCompiler::~VulkanGraphCompiler() = default;

    VulkanCompileResult VulkanGraphCompiler::Compile(std::shared_ptr<const FrozenFrameGraph> graph,
                                                     VulkanFrameContext                     &ctx,
                                                     BackendFrameSlot                        slot,
                                                     const ResolvedFrameGraphHandles        &resolved,
                                                     const FrameGraphAnalysis               &analysis,
                                                     VulkanGraphResources                   *reusableResources) noexcept
    {
        const uint64_t rpMissesBefore = device.GetRenderPassCache().GetStats().misses;
        const uint64_t fbMissesBefore = device.GetFramebufferCache().GetStats().misses;

        auto prepared = PrepareVulkanCompile(device, ctx, *graph, resolved, analysis, dynamicRendering, reusableResources);
        if (auto *error = std::get_if<FrameError>(&prepared))
            return std::move(*error);
        if (std::holds_alternative<FrameNoWork>(prepared))
            return FrameNoWork{};

        auto       &compiled  = std::get<VulkanPreparedCompile>(prepared);
        const auto &semantic  = analysis;
        const auto &rpPlan    = compiled.rpPlan;
        auto       &resources = *compiled.resources;
        // Always release per-frame raw graph/binding pointers before returning so reused slot resources stay clean.
        struct ClearFrameStateGuard {
            VulkanGraphResources &target;
            ~ClearFrameStateGuard() noexcept
            {
                target.ClearFrameState();
            }
        } clearGuard{resources};
        auto        plan = std::move(compiled.plan);
        const auto &data = graph->GetData();

        auto emitter = dynamicRendering ? CreateVulkanDynamicScopeEmitter(device, bindlessEnabled)
                                        : CreateVulkanRenderPassScopeEmitter(device, bindlessEnabled);

        std::vector<uint32_t> rasterDrawCounts;
        for (const auto &plannedStep : rpPlan.steps) {
            if (!plannedStep.isRenderPass) {
                const uint32_t index = plannedStep.index;
                const auto    &pass  = data.passes[index];
                const auto    &uses  = semantic.passResourceUses[index];
                if (const auto *clear = std::get_if<ClearImagePass>(&pass)) {
                    if (auto error = emitter->EmitClear(resources, *clear, index))
                        return std::move(*error);
                    continue;
                }
                if (const auto *copy = std::get_if<BufferCopyPass>(&pass)) {
                    auto step = resources.Copy(*copy, uses);
                    if (auto *error = std::get_if<FrameError>(&step))
                        return std::move(*error);
                    auto transfer        = std::move(std::get<VulkanTransferStep>(step));
                    transfer.profilePass = copy->profileLabel.empty() ? UINT32_MAX : index;
                    if (auto error = emitter->EmitTransfer(std::move(transfer)))
                        return std::move(*error);
                    continue;
                }
                if (const auto *copy = std::get_if<BufferImageCopyPass>(&pass)) {
                    auto step = resources.Copy(*copy, uses);
                    if (auto *error = std::get_if<FrameError>(&step))
                        return std::move(*error);
                    auto transfer        = std::move(std::get<VulkanTransferStep>(step));
                    transfer.profilePass = copy->profileLabel.empty() ? UINT32_MAX : index;
                    if (auto error = emitter->EmitTransfer(std::move(transfer)))
                        return std::move(*error);
                    continue;
                }
                if (const auto *compute = std::get_if<FrameComputePass>(&pass)) {
                    auto step = ResolveVulkanCompute(device, ctx, slot, resources, *compute, uses);
                    if (auto *error = std::get_if<FrameError>(&step))
                        return std::move(*error);
                    auto comp        = std::move(std::get<VulkanComputeStep>(step));
                    comp.profilePass = compute->profileLabel.empty() ? UINT32_MAX : index;
                    if (auto error = emitter->EmitCompute(std::move(comp)))
                        return std::move(*error);
                    continue;
                }
                return FrameError{FrameErrorCode::INVALID_STATE, "Expected non-raster pass"};
            }

            const auto &rp = rpPlan.renderPasses[plannedStep.index];
            if (auto error = emitter->EmitRenderPass(ctx, slot, resources, data, semantic, rp, *plan, rasterDrawCounts))
                return std::move(*error);
        }

        const auto ranges = PlanVulkanDrawChunks(*plan, rasterDrawCounts, ctx.GetPlannedParallelWorkers(), ctx.GetMaxRecordings());
        emitter->FinalizeFragments(*plan, ranges, rasterDrawCounts, ctx);

        VulkanBarriers finalBarriers;
        resources.Finish(semantic, finalBarriers);
        plan->encoder                 = emitter->Finish(std::move(finalBarriers));
        plan->resources               = std::move(resources.bindings);
        plan->graph                   = std::move(graph);
        plan->bindingGroupCacheHits   = resources.bindingGroupCacheHits;
        plan->bindingGroupCacheMisses = resources.bindingGroupCacheMisses;
        const uint64_t rpMissesAfter  = device.GetRenderPassCache().GetStats().misses;
        const uint64_t fbMissesAfter  = device.GetFramebufferCache().GetStats().misses;
        plan->nativeObjectsCreated    = resources.nativeObjectsCreated +
                                     static_cast<uint32_t>(rpMissesAfter > rpMissesBefore ? (rpMissesAfter - rpMissesBefore) : 0u) +
                                     static_cast<uint32_t>(fbMissesAfter > fbMissesBefore ? (fbMissesAfter - fbMissesBefore) : 0u);
        return plan;
    }
} // namespace sky::aurora
