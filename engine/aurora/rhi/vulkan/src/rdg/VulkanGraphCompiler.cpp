#include "VulkanGraphCompiler.h"

#include <rdg/VulkanRenderBackend.h>

namespace sky::aurora {
    VulkanGraphCompiler::VulkanGraphCompiler(VulkanDevice                                &device,
                                             bool                                         dynamicRendering,
                                             std::shared_ptr<const IVulkanBindingBackend> bindingBackend)
        : device(device)
        , dynamicRendering(dynamicRendering)
        , bindingBackend(bindingBackend ? std::move(bindingBackend) : CreateVulkanDescriptorSetBackend(device))
    {
    }

    VulkanGraphCompiler::~VulkanGraphCompiler() = default;

    VulkanCompileResult VulkanGraphCompiler::Compile(std::shared_ptr<const FrozenFrameGraph> graph,
                                                     VulkanRenderBackend                    &backend,
                                                     BackendFrameSlot                        slot,
                                                     const ResolvedFrameGraphHandles        &resolved) noexcept
    {
        auto prepared = PrepareVulkanCompile(device, *graph, slot, resolved, dynamicRendering);
        if (auto *error = std::get_if<FrameError>(&prepared))
            return std::move(*error);
        if (std::holds_alternative<FrameNoWork>(prepared))
            return FrameNoWork{};

        auto       &compiled  = std::get<VulkanPreparedCompile>(prepared);
        const auto &semantic  = compiled.semantic;
        const auto &rpPlan    = compiled.rpPlan;
        auto       &resources = *compiled.resources;
        auto        plan      = std::move(compiled.plan);
        const auto &data      = graph->GetData();

        auto emitter = dynamicRendering ? CreateVulkanDynamicScopeEmitter(device, bindingBackend)
                                        : CreateVulkanRenderPassScopeEmitter(device, bindingBackend);

        std::vector<uint32_t> rasterDrawCounts;
        for (const auto &plannedStep : rpPlan.steps) {
            if (!plannedStep.isRenderPass) {
                const uint32_t index = plannedStep.index;
                const auto    &pass  = data.passes[index];
                const auto    &uses  = semantic.passResourceUses[index];
                if (const auto *clear = std::get_if<ClearImagePass>(&pass)) {
                    if (auto error = emitter->EmitClear(resources, *clear, index, slot.epoch))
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
                    auto step = ResolveVulkanCompute(device, backend, slot, resources, *bindingBackend, *compute, uses);
                    if (auto *error = std::get_if<FrameError>(&step))
                        return std::move(*error);
                    auto comp        = std::move(std::get<VulkanComputeStep>(step));
                    comp.profilePass = compute->profileLabel.empty() ? UINT32_MAX : index;
                    if (auto error = emitter->EmitCompute(std::move(comp)))
                        return std::move(*error);
                    continue;
                }
                if (const auto *custom = std::get_if<FrameCustomPass>(&pass)) {
                    auto step = resources.Custom(*custom, uses);
                    if (auto *error = std::get_if<FrameError>(&step))
                        return std::move(*error);
                    auto cust        = std::move(std::get<VulkanCustomStep>(step));
                    cust.profilePass = custom->profileLabel.empty() ? UINT32_MAX : index;
                    if (auto error = emitter->EmitCustom(std::move(cust)))
                        return std::move(*error);
                    continue;
                }
                return FrameError{FrameErrorCode::INVALID_STATE, "Expected non-raster pass"};
            }

            const auto &rp = rpPlan.renderPasses[plannedStep.index];
            if (auto error = emitter->EmitRenderPass(backend, slot, resources, data, semantic, rp, *plan, rasterDrawCounts))
                return std::move(*error);
        }

        const auto ranges = PlanVulkanDrawChunks(*plan, rasterDrawCounts, backend.GetPlannedParallelWorkers(), backend.GetMaxRecordings());
        emitter->FinalizeFragments(*plan, ranges, rasterDrawCounts, backend);

        VulkanBarriers finalBarriers;
        resources.Finish(semantic, finalBarriers);
        plan->encoder   = emitter->Finish(std::move(finalBarriers));
        plan->resources = std::move(resources.bindings);
        plan->graph     = std::move(graph);
        return plan;
    }
} // namespace sky::aurora
