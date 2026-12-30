#include "VulkanFrameContext.h"

#include "VulkanFrameCompiler.h"
#include "VulkanGraphCompiler.h"
#include "VulkanGraphResources.h"
#include "VulkanRenderPassCache.h"
#include "VulkanSync.h"
#include <VulkanBuffer.h>
#include <VulkanCommandPool.h>
#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanSemaphore.h>
#include <VulkanShader.h>
#include <aurora/backend/RenderWorkerContext.h>
#include <common/FrameEncodingDispatcher.h>
#include <core/template/SmallVector.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

namespace sky::aurora {
    namespace {
        struct VulkanQuerySlot {
            VkQueryPool pool     = VK_NULL_HANDLE;
            uint32_t    capacity = 0;
        };

        class VulkanProfile final : public FrameGpuProfileReader {
        public:
            explicit VulkanProfile(VulkanDevice &device) : device(device)
            {
            }

            std::optional<FrameError>
            Init(VulkanQuerySlot &slot, uint64_t cachedMask, double cachedPeriod, const VulkanCompiledFrame &plan, uint32_t &outNativeCreated)
            {
                const auto &fn = device.GetDeviceFn();
                if (!fn.vkCreateQueryPool || !fn.vkDestroyQueryPool || !fn.vkCmdResetQueryPool || !fn.vkCmdWriteTimestamp ||
                    !fn.vkGetQueryPoolResults) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan timestamp entry points unavailable"};
                }
                if (!cachedMask) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Graphics queue has no timestamp support"};
                }
                mask               = cachedMask;
                period             = cachedPeriod;
                const auto &passes = plan.graph->GetData().passes;
                if (passes.size() > 4096) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Profiling supports at most 4096 graph passes"};
                }
                querySlots.assign(passes.size(), UINT32_MAX);
                for (const auto pass : plan.livePasses) {
                    std::string label;
                    if (const auto *raster = std::get_if<FrameRasterPass>(&passes[pass])) {
                        label = raster->profileLabel.empty() ? "raster" : raster->profileLabel;
                    } else if (const auto *copy = std::get_if<BufferCopyPass>(&passes[pass]); copy && !copy->profileLabel.empty()) {
                        label = copy->profileLabel;
                    } else if (const auto *imgCopy = std::get_if<BufferImageCopyPass>(&passes[pass]); imgCopy && !imgCopy->profileLabel.empty()) {
                        label = imgCopy->profileLabel;
                    } else if (const auto *clear = std::get_if<ClearImagePass>(&passes[pass]); clear && !clear->profileLabel.empty()) {
                        label = clear->profileLabel;
                    } else if (const auto *compute = std::get_if<FrameComputePass>(&passes[pass]); compute && !compute->profileLabel.empty()) {
                        label = compute->profileLabel;
                    } else {
                        continue;
                    }
                    const uint32_t denseSlot = 2u + 2u * static_cast<uint32_t>(profile.intervals.size());
                    querySlots[pass]         = denseSlot;
                    profile.intervals.push_back({pass, std::move(label), 0});
                }
                queryCount = 2u + 2u * static_cast<uint32_t>(profile.intervals.size());
                if (!slot.pool || slot.capacity < queryCount) {
                    if (slot.pool) {
                        fn.vkDestroyQueryPool(device.GetNativeHandle(), slot.pool, nullptr);
                        slot.pool     = VK_NULL_HANDLE;
                        slot.capacity = 0;
                    }
                    const uint32_t        allocated = std::max<uint32_t>(queryCount, 64u);
                    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                    info.queryType     = VK_QUERY_TYPE_TIMESTAMP;
                    info.queryCount    = allocated;
                    const auto created = fn.vkCreateQueryPool(device.GetNativeHandle(), &info, nullptr, &slot.pool);
                    if (created != VK_SUCCESS) {
                        return VulkanFrameError(created, FrameErrorCode::OUT_OF_MEMORY);
                    }
                    slot.capacity = allocated;
                    ++outNativeCreated;
                }
                pool                       = slot.pool;
                profile.transientPoolBytes = device.GetTransientPool().GetStats().bytes;
                profile.queryBytes         = uint64_t(slot.capacity) * sizeof(uint64_t);
                return {};
            }

            FrameGpuProfileResult Read() const override
            {
                auto                  result = profile;
                std::vector<uint64_t> timestamps(queryCount, 0);
                const auto            status = device.GetDeviceFn().vkGetQueryPoolResults(
                    device.GetNativeHandle(), pool, 0, queryCount, timestamps.size() * sizeof(uint64_t), timestamps.data(), sizeof(uint64_t),
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                if (status != VK_SUCCESS) {
                    return VulkanFrameError(status, FrameErrorCode::INVALID_STATE);
                }
                result.totalMilliseconds = double((timestamps[1] - timestamps[0]) & mask) * period * 1.e-6;
                for (size_t i = 0; i < result.intervals.size(); ++i) {
                    const size_t base                = 2 + 2 * i;
                    result.intervals[i].milliseconds = double((timestamps[base + 1] - timestamps[base]) & mask) * period * 1.e-6;
                }
                return result;
            }

            VkQueryPool           pool       = VK_NULL_HANDLE;
            uint32_t              queryCount = 0;
            std::vector<uint32_t> querySlots;

        private:
            VulkanDevice   &device;
            uint64_t        mask   = 0;
            double          period = 0;
            FrameGpuProfile profile;
        };

        struct VulkanLaneSet {
            uint64_t                                                      poolGeneration = 0;
            uint32_t                                                      workerCount    = 0;
            std::vector<ParallelLane<VulkanCommandPool, VkCommandBuffer>> workerLanes;
        };

        struct VulkanFramePayload {
            FrameResourceBindings               resources;
            std::unique_ptr<VulkanFrameEncoder> encoder;
            std::shared_ptr<VulkanLaneSet>      laneSet;
        };

        struct VulkanOwnerSlot {
            std::unique_ptr<VulkanCommandPool> primaryPool;
            CommandBuffer                     *primaryCmd          = nullptr;
            CommandBuffer                     *qfotAcquireCmd      = nullptr;
            std::unique_ptr<VulkanCommandPool> readbackPool;
            CommandBuffer                     *readbackCmd         = nullptr;
            bool                               readbackPoolDirty   = false;
            VulkanPendingGraphicsUploadSync    stagedUploadSync;
            uint32_t                           encodeNativeCreated = 0;
        };

        struct TransientDescPoolEntry {
            VkDescriptorPool pool     = VK_NULL_HANDLE;
            uint32_t         maxSets  = 0;
            uint32_t         maxRes   = 0;
            uint32_t         maxSmp   = 0;
            uint32_t         usedSets = 0;
            uint32_t         usedRes  = 0;
            uint32_t         usedSmp  = 0;
        };

        // Per-slot Region 3 transient descriptor pools created WITHOUT VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT.
        struct TransientDescSlot {
            std::vector<TransientDescPoolEntry> pools;
            uint32_t                            totalSetsUsed = 0;
            uint32_t                            totalResUsed  = 0;
            uint32_t                            totalSmpUsed  = 0;
        };
    } // namespace

    struct VulkanFrameContext::EncodingSession : FrameEncodingBatch<VulkanCompiledFrame, VkCommandBuffer, VulkanProfile> {
        uint32_t                       encodeWorkers = 1;
        std::shared_ptr<VulkanLaneSet> laneSet;
    };

    struct VulkanFrameContext::State {
        std::unique_ptr<VulkanGraphCompiler>               compiler;
        std::vector<std::unique_ptr<VulkanGraphResources>> slotGraphResources;
        std::vector<VulkanOwnerSlot>                       ownerSlots;
        std::vector<VulkanQuerySlot>                       querySlots;
        std::vector<TransientDescSlot>                     descSlots;
        std::vector<std::shared_ptr<EncodingSession>>      sessions;
        std::shared_ptr<VulkanLaneSet>                     activeLaneSet;
        bool                                               gpuProfiling = false;

        // Region 3 Descriptor Set HWM sizing across frames of this context.
        uint32_t hwmSets = 0;
        uint32_t hwmRes  = 0;
        uint32_t hwmSmp  = 0;

        // Per-context Vulkan 1.2 native timeline semaphore waiter.
        SemaphorePtr          contextTimelineSema;
        SemaphorePtr          stopTimelineSema;
        PFN_vkSignalSemaphore pfnSignalSemaphore = nullptr;
        std::atomic_bool      stoppingWaiter{false};
        std::thread           waiterThread;

        VkResult CreateTransientPool(VulkanDevice           &dev,
                                     uint32_t                maxSets,
                                     uint32_t                maxRes,
                                     uint32_t                maxSmp,
                                     TransientDescPoolEntry &out) const noexcept
        {
            std::vector<VkDescriptorPoolSize> sizes;
            sizes.reserve(8);
            if (maxSmp > 0u) {
                sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, maxSmp});
            }
            if (maxRes > 0u) {
                for (auto type : {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT}) {
                    sizes.push_back({type, maxRes});
                }
            }
            // Region 3 transient pools omit FREE_DESCRIPTOR_SET_BIT and reset wholesale on BeginSlot/rollback.
            VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            info.flags         = 0u;
            info.maxSets       = std::max(1u, maxSets);
            info.poolSizeCount = static_cast<uint32_t>(sizes.size());
            info.pPoolSizes    = sizes.data();
            VkDescriptorPool pool = VK_NULL_HANDLE;
            const VkResult   res  = dev.GetDeviceFn().vkCreateDescriptorPool(dev.GetNativeHandle(), &info, nullptr, &pool);
            if (res == VK_SUCCESS) {
                out.pool     = pool;
                out.maxSets  = info.maxSets;
                out.maxRes   = maxRes;
                out.maxSmp   = maxSmp;
                out.usedSets = 0;
                out.usedRes  = 0;
                out.usedSmp  = 0;
            }
            return res;
        }

        VkResult ResetTransientDescSlotPools(VulkanDevice &dev, TransientDescSlot &slot) noexcept
        {
            const auto &fn = dev.GetDeviceFn();
            for (auto &entry : slot.pools) {
                if (entry.pool != VK_NULL_HANDLE) {
                    const VkResult res = fn.vkResetDescriptorPool(dev.GetNativeHandle(), entry.pool, 0u);
                    if (res != VK_SUCCESS) {
                        return res;
                    }
                }
                entry.usedSets = 0;
                entry.usedRes  = 0;
                entry.usedSmp  = 0;
            }
            slot.totalSetsUsed = 0;
            slot.totalResUsed  = 0;
            slot.totalSmpUsed  = 0;
            return VK_SUCCESS;
        }

        void DestroyTransientDescSlotPools(VulkanDevice &dev, TransientDescSlot &slot) noexcept
        {
            const auto &fn = dev.GetDeviceFn();
            for (auto &entry : slot.pools) {
                if (entry.pool != VK_NULL_HANDLE) {
                    fn.vkDestroyDescriptorPool(dev.GetNativeHandle(), entry.pool, nullptr);
                    entry.pool = VK_NULL_HANDLE;
                }
            }
            slot.pools.clear();
            slot.totalSetsUsed = 0;
            slot.totalResUsed  = 0;
            slot.totalSmpUsed  = 0;
        }

        void StopWaiter(VulkanDevice &dev) noexcept
        {
            const bool alreadyStopping = stoppingWaiter.exchange(true, std::memory_order_acq_rel);
            if (!alreadyStopping && stopTimelineSema && pfnSignalSemaphore) {
                VkSemaphoreSignalInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
                sig.semaphore = static_cast<VulkanSemaphore *>(stopTimelineSema.Get())->GetNativeHandle();
                sig.value     = 1u;
                pfnSignalSemaphore(dev.GetNativeHandle(), &sig);
            }
            if (waiterThread.joinable()) {
                waiterThread.join();
            }
        }

        void DrainSessionsAndStopWaiter(VulkanDevice &dev) noexcept
        {
            for (auto &sess : sessions) {
                if (sess) {
                    sess->cancelled.store(true, std::memory_order_release);
                    DrainParallelBatch(sess);
                    sess->plan.reset();
                    sess->profile.reset();
                    sess->laneSet.reset();
                    sess.reset();
                }
            }
            sessions.clear();
            StopWaiter(dev);
        }

        bool EncodeSecondaryTask(VulkanDevice              &dev,
                                 EncodingSession           &batch,
                                 uint32_t                   taskIndex,
                                 const RenderWorkerContext &workerCtx) noexcept
        {
            if (batch.cancelled.load(std::memory_order_acquire)) {
                return true;
            }
            if (!batch.laneSet || workerCtx.workerIndex >= batch.laneSet->workerCount ||
                workerCtx.poolGeneration != batch.laneSet->poolGeneration) {
                batch.errors[taskIndex] = FrameError{FrameErrorCode::ENCODE_FAILED, "Worker context does not match active ParallelLane set"};
                return false;
            }
            const uint32_t slotIdx = batch.ticket.frame.slot.slot;
            auto          &part    = batch.laneSet->workerLanes[workerCtx.workerIndex].perSlot[slotIdx];
            const auto    &fn      = dev.GetDeviceFn();
            const auto     fail    = [&](VkResult status) {
                batch.errors[taskIndex] = VulkanFrameError(status, FrameErrorCode::ENCODE_FAILED);
                return false;
            };
            if (part.sessionId != batch.ticket.sessionId) {
                const auto reset = fn.vkResetCommandPool(dev.GetNativeHandle(), part.pool->GetNativeHandle(), 0u);
                if (reset != VK_SUCCESS) {
                    return fail(reset);
                }
                part.sessionId = batch.ticket.sessionId;
                part.issued    = 0u;
            }
            const uint32_t ordinal = part.issued++;
            if (ordinal == part.commands.size()) {
                VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                allocInfo.commandPool        = part.pool->GetNativeHandle();
                allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
                allocInfo.commandBufferCount = 1u;
                VkCommandBuffer cmd          = VK_NULL_HANDLE;
                const auto      status       = fn.vkAllocateCommandBuffers(dev.GetNativeHandle(), &allocInfo, &cmd);
                if (status != VK_SUCCESS) {
                    --part.issued;
                    return fail(status);
                }
                part.commands.push_back(cmd);
            }
            const VkCommandBuffer                   command = part.commands[ordinal];
            const auto                             &task    = batch.plan->encodeTasks[taskIndex];
            const auto                             &pass    = batch.plan->rasterPasses[task.rasterPass];
            VkCommandBufferInheritanceInfo          inheritance{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
            VkCommandBufferInheritanceRenderingInfo rendering{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
            if (const auto *traditional = std::get_if<VulkanRenderPassInheritance>(&pass.inheritance)) {
                inheritance = traditional->GetInfo();
            } else {
                rendering         = std::get<VulkanRenderingInheritance>(pass.inheritance).GetInfo();
                inheritance.pNext = &rendering;
            }
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags            = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
            begin.pInheritanceInfo = &inheritance;
            if (const VkResult begun = fn.vkBeginCommandBuffer(command, &begin); begun != VK_SUCCESS) {
                return fail(begun);
            }
            batch.plan->encoder->EncodeFragment(dev, command, pass, task);
            if (const VkResult ended = fn.vkEndCommandBuffer(command); ended != VK_SUCCESS) {
                return fail(ended);
            }
            batch.fragments[taskIndex] = command;
            return true;
        }
    };

    VulkanFrameContext::VulkanFrameContext(VulkanRenderBackend &backend, TimelineId timelineId) noexcept
        : RhiFrameContextBase(backend, timelineId), vkBackend(backend), ctxState(std::make_unique<State>())
    {
    }

    VulkanFrameContext::~VulkanFrameContext()
    {
        ctxState->DrainSessionsAndStopWaiter(vkBackend.GetVulkanDevice());
        ShutdownContext();
    }

    VulkanDevice &VulkanFrameContext::GetVulkanDevice() noexcept
    {
        return vkBackend.GetVulkanDevice();
    }

    const VulkanDevice &VulkanFrameContext::GetVulkanDevice() const noexcept
    {
        return vkBackend.GetVulkanDevice();
    }

    uint32_t VulkanFrameContext::GetPlannedParallelWorkers() const noexcept
    {
        return vkBackend.GetPlannedParallelWorkers();
    }

    bool VulkanFrameContext::InitContext(const FrameContextInit &init) noexcept
    {
        auto          &dev      = vkBackend.GetVulkanDevice();
        const uint32_t inflight = init.inflightFrames;

        ctxState->compiler = std::make_unique<VulkanGraphCompiler>(dev, dev.IsDynamicRenderingEnabled(), vkBackend.IsBindlessEnabled());
        ctxState->slotGraphResources.reserve(inflight);
        ctxState->ownerSlots.resize(inflight);
        ctxState->querySlots.resize(inflight);
        ctxState->descSlots.resize(inflight);
        ctxState->sessions.resize(inflight);

        const uint32_t gfxFamily = dev.GetQueueFamilyIndex(QueueType::GRAPHICS);
        for (uint32_t i = 0; i < inflight; ++i) {
            ctxState->slotGraphResources.push_back(std::make_unique<VulkanGraphResources>(dev));
            auto &owner = ctxState->ownerSlots[i];
            owner.primaryPool = std::make_unique<VulkanCommandPool>(
                dev, gfxFamily, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
            if (!owner.primaryPool->Init()) {
                return false;
            }
            owner.primaryCmd     = owner.primaryPool->Allocate();
            owner.qfotAcquireCmd = owner.primaryPool->Allocate();
            if (!owner.primaryCmd || !owner.qfotAcquireCmd) {
                return false;
            }
        }

        // Start per-context Vulkan 1.2 native timeline semaphore completion waiter thread.
        ctxState->contextTimelineSema = SemaphorePtr(dev.CreateSema({SemaphoreType::TIMELINE, 0}));
        ctxState->stopTimelineSema    = SemaphorePtr(dev.CreateSema({SemaphoreType::TIMELINE, 0}));
        if (!ctxState->contextTimelineSema || !ctxState->stopTimelineSema) {
            return false;
        }
        const auto &fn = dev.GetDeviceFn();
        if (!fn.vkWaitSemaphores || !fn.vkGetSemaphoreCounterValue || !fn.vkSignalSemaphore) {
            return false;
        }
        ctxState->pfnSignalSemaphore = fn.vkSignalSemaphore;
        ctxState->waiterThread       = std::thread([this]() {
            auto       &vkDev     = vkBackend.GetVulkanDevice();
            VkDevice    nativeDev = vkDev.GetNativeHandle();
            VkSemaphore gfxSema   = static_cast<VulkanSemaphore *>(ctxState->contextTimelineSema.Get())->GetNativeHandle();
            VkSemaphore stopSema  = static_cast<VulkanSemaphore *>(ctxState->stopTimelineSema.Get())->GetNativeHandle();
            uint64_t    lastGfx   = 0;

            while (!ctxState->stoppingWaiter.load(std::memory_order_acquire)) {
                const auto liveWait = vkDev.GetDeviceFn().vkWaitSemaphores;
                if (!liveWait) {
                    break;
                }
                VkSemaphore         semas[2]  = {gfxSema, stopSema};
                uint64_t            values[2] = {lastGfx + 1u, 1u};
                VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                waitInfo.flags          = VK_SEMAPHORE_WAIT_ANY_BIT;
                waitInfo.semaphoreCount = 2u;
                waitInfo.pSemaphores    = semas;
                waitInfo.pValues        = values;

                const VkResult res = liveWait(nativeDev, &waitInfo, UINT64_MAX);
                if (ctxState->stoppingWaiter.load(std::memory_order_acquire)) {
                    break;
                }
                if (res != VK_SUCCESS && res != VK_TIMEOUT) {
                    if (res == VK_ERROR_DEVICE_LOST) {
                        ObserveFailure(VulkanFrameError(res, FrameErrorCode::DEVICE_LOST));
                    }
                    NotifyCompletionCallback();
                    break;
                }
                uint64_t   curGfx  = lastGfx;
                const auto liveGet = vkDev.GetDeviceFn().vkGetSemaphoreCounterValue;
                if (liveGet && liveGet(nativeDev, gfxSema, &curGfx) == VK_SUCCESS && curGfx > lastGfx) {
                    lastGfx = curGfx;
                    NotifyGpuTimelineCompleted(curGfx);
                } else if (res == VK_SUCCESS) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });

        return true;
    }

    void VulkanFrameContext::OnShutdownContext() noexcept
    {
        auto &dev = vkBackend.GetVulkanDevice();
        ctxState->DrainSessionsAndStopWaiter(dev);

        for (auto &owner : ctxState->ownerSlots) {
            owner.stagedUploadSync = {};
        }
        ctxState->ownerSlots.clear();
        ctxState->activeLaneSet.reset();
        ctxState->slotGraphResources.clear();

        const auto &fn = dev.GetDeviceFn();
        for (auto &query : ctxState->querySlots) {
            if (query.pool != VK_NULL_HANDLE) {
                fn.vkDestroyQueryPool(dev.GetNativeHandle(), query.pool, nullptr);
                query.pool     = VK_NULL_HANDLE;
                query.capacity = 0;
            }
        }
        ctxState->querySlots.clear();

        for (auto &descSlot : ctxState->descSlots) {
            ctxState->DestroyTransientDescSlotPools(dev, descSlot);
        }
        ctxState->descSlots.clear();

        ctxState->contextTimelineSema = {};
        ctxState->stopTimelineSema    = {};
    }

    FrameOperationResult VulkanFrameContext::OnResetSlotResources(uint32_t slotIndex) noexcept
    {
        auto &dev = vkBackend.GetVulkanDevice();
        if (slotIndex < ctxState->ownerSlots.size()) {
            auto &owner               = ctxState->ownerSlots[slotIndex];
            owner.encodeNativeCreated = 0;
            if (owner.readbackPool && owner.readbackPoolDirty) {
                const auto resetRes = owner.readbackPool->TryReset();
                if (!resetRes.Succeeded()) {
                    return FrameError{resetRes.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST
                                                                                       : FrameErrorCode::INVALID_STATE,
                                      "Failed to reset Vulkan readback command pool", resetRes.error};
                }
                owner.readbackPoolDirty = false;
            }
        }
        if (slotIndex < ctxState->descSlots.size()) {
            auto &descSlot    = ctxState->descSlots[slotIndex];
            ctxState->hwmSets = std::max(ctxState->hwmSets, descSlot.totalSetsUsed);
            ctxState->hwmRes  = std::max(ctxState->hwmRes, descSlot.totalResUsed);
            ctxState->hwmSmp  = std::max(ctxState->hwmSmp, descSlot.totalSmpUsed);

            if (descSlot.pools.size() > 1u) {
                // Consolidate overflow pools back into a single pool sized by HWM + headroom.
                const auto    &init       = GetInitInfo();
                const uint32_t targetSets = std::min(
                    init.descriptorSets, std::max<uint32_t>(64u, ctxState->hwmSets + std::max<uint32_t>(32u, ctxState->hwmSets / 4u)));
                const uint32_t targetRes = std::min(
                    init.transientResourceDescriptors,
                    std::max<uint32_t>(128u, ctxState->hwmRes + std::max<uint32_t>(64u, ctxState->hwmRes / 4u)));
                const uint32_t targetSmp = std::min(
                    init.transientSamplerDescriptors,
                    std::max<uint32_t>(32u, ctxState->hwmSmp + std::max<uint32_t>(16u, ctxState->hwmSmp / 4u)));
                ctxState->DestroyTransientDescSlotPools(dev, descSlot);
                TransientDescPoolEntry consolidated{};
                const VkResult         res = ctxState->CreateTransientPool(dev, targetSets, targetRes, targetSmp, consolidated);
                if (res != VK_SUCCESS) {
                    return VulkanFrameError(res, FrameErrorCode::OUT_OF_MEMORY);
                }
                descSlot.pools.push_back(consolidated);
            } else {
                const VkResult res = ctxState->ResetTransientDescSlotPools(dev, descSlot);
                if (res != VK_SUCCESS) {
                    return VulkanFrameError(res, FrameErrorCode::INVALID_STATE);
                }
            }
        }
        return FrameOperationComplete{};
    }

    void VulkanFrameContext::OnBeginCompileTransaction(BackendFrameSlot slot) noexcept
    {
        auto &dev = vkBackend.GetVulkanDevice();
        if (slot.slot < ctxState->descSlots.size() && ctxState->descSlots[slot.slot].totalSetsUsed > 0u) {
            (void)ctxState->ResetTransientDescSlotPools(dev, ctxState->descSlots[slot.slot]);
        }
    }

    std::optional<FrameError> VulkanFrameContext::OnRollbackCompileTransaction(BackendFrameSlot slot) noexcept
    {
        auto &dev = vkBackend.GetVulkanDevice();
        if (slot.slot < ctxState->descSlots.size() && ctxState->descSlots[slot.slot].totalSetsUsed > 0u) {
            const VkResult res = ctxState->ResetTransientDescSlotPools(dev, ctxState->descSlots[slot.slot]);
            if (res != VK_SUCCESS) {
                auto err = VulkanFrameError(res, FrameErrorCode::COMPILE_FAILED);
                ObserveFailure(err);
                return err;
            }
        }
        return std::nullopt;
    }

    std::variant<FrameError, VkDescriptorSet> VulkanFrameContext::AllocateTransientDescriptorSet(
        BackendFrameSlot slot, const VulkanShader &shader, uint32_t physicalSet, uint32_t &outNativeCreated)
    {
        if (auto err = ValidateAllocationSlot(slot)) {
            return std::move(*err);
        }
        if (slot.slot >= ctxState->descSlots.size()) {
            return FrameError{FrameErrorCode::STALE_LEASE};
        }
        auto &dev = vkBackend.GetVulkanDevice();
        if (shader.GetDevice() != &dev) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        }
        const VkDescriptorSetLayout layout = shader.GetDescriptorSetLayout(physicalSet);
        if (layout == VK_NULL_HANDLE) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        }
        uint64_t   resources = 0;
        uint64_t   samplers  = 0;
        const auto found     = shader.GetBindingPlan().sets.find(physicalSet);
        if (found == shader.GetBindingPlan().sets.end()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Physical descriptor set is absent from target binding plan"};
        }
        for (const auto &binding : found->second.bindings) {
            (binding.type == ShaderResourceType::SAMPLER ? samplers : resources) += binding.count;
        }

        const auto &init     = GetInitInfo();
        auto       &descSlot = ctxState->descSlots[slot.slot];
        if (resources > init.transientResourceDescriptors - descSlot.totalResUsed ||
            samplers > init.transientSamplerDescriptors - descSlot.totalSmpUsed ||
            descSlot.totalSetsUsed >= init.descriptorSets) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan transient descriptor budget exhausted"};
        }

        const auto &fn   = dev.GetDeviceFn();
        const auto  fail = [&](VkResult status) {
            auto err = VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
            ObserveFailure(err);
            return err;
        };

        // Try existing transient pools on this slot before creating an overflow pool.
        for (auto &entry : descSlot.pools) {
            if (entry.usedSets >= entry.maxSets || resources > entry.maxRes - entry.usedRes || samplers > entry.maxSmp - entry.usedSmp) {
                continue;
            }
            VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocInfo.descriptorPool     = entry.pool;
            allocInfo.descriptorSetCount = 1u;
            allocInfo.pSetLayouts        = &layout;
            VkDescriptorSet result       = VK_NULL_HANDLE;
            const VkResult  status       = fn.vkAllocateDescriptorSets(dev.GetNativeHandle(), &allocInfo, &result);
            if (status == VK_SUCCESS) {
                entry.usedSets += 1u;
                entry.usedRes += static_cast<uint32_t>(resources);
                entry.usedSmp += static_cast<uint32_t>(samplers);
                descSlot.totalSetsUsed += 1u;
                descSlot.totalResUsed += static_cast<uint32_t>(resources);
                descSlot.totalSmpUsed += static_cast<uint32_t>(samplers);
                return result;
            }
            if (status != VK_ERROR_OUT_OF_POOL_MEMORY && status != VK_ERROR_FRAGMENTED_POOL) {
                return fail(status);
            }
        }

        // Size initial or overflow pool from prior-frame HWM + headroom, clamped to context budget.
        const uint32_t desiredSets = descSlot.pools.empty()
                                         ? std::min(init.descriptorSets,
                                                    std::max<uint32_t>({64u, std::min(init.descriptorSets, 256u),
                                                                        ctxState->hwmSets + std::max<uint32_t>(32u, ctxState->hwmSets / 4u)}))
                                         : std::min(init.descriptorSets, std::max<uint32_t>(64u, init.descriptorSets - descSlot.totalSetsUsed));
        const uint32_t desiredRes =
            descSlot.pools.empty()
                ? std::min(init.transientResourceDescriptors,
                           std::max<uint32_t>({static_cast<uint32_t>(resources), std::min(init.transientResourceDescriptors, 1024u),
                                               ctxState->hwmRes + std::max<uint32_t>(64u, ctxState->hwmRes / 4u)}))
                : std::min(init.transientResourceDescriptors,
                           std::max<uint32_t>(static_cast<uint32_t>(resources), init.transientResourceDescriptors - descSlot.totalResUsed));
        const uint32_t desiredSmp =
            descSlot.pools.empty()
                ? std::min(init.transientSamplerDescriptors,
                           std::max<uint32_t>({static_cast<uint32_t>(samplers), std::min(init.transientSamplerDescriptors, 128u),
                                               ctxState->hwmSmp + std::max<uint32_t>(16u, ctxState->hwmSmp / 4u)}))
                : std::min(init.transientSamplerDescriptors,
                           std::max<uint32_t>(static_cast<uint32_t>(samplers), init.transientSamplerDescriptors - descSlot.totalSmpUsed));

        TransientDescPoolEntry newPool{};
        if (const VkResult res = ctxState->CreateTransientPool(dev, std::max(1u, desiredSets), desiredRes, desiredSmp, newPool);
            res != VK_SUCCESS) {
            return fail(res);
        }
        ++outNativeCreated;
        descSlot.pools.push_back(newPool);
        auto &entry = descSlot.pools.back();

        VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocInfo.descriptorPool     = entry.pool;
        allocInfo.descriptorSetCount = 1u;
        allocInfo.pSetLayouts        = &layout;
        VkDescriptorSet result       = VK_NULL_HANDLE;
        const VkResult  status       = fn.vkAllocateDescriptorSets(dev.GetNativeHandle(), &allocInfo, &result);
        if (status != VK_SUCCESS) {
            return fail(status);
        }
        entry.usedSets += 1u;
        entry.usedRes += static_cast<uint32_t>(resources);
        entry.usedSmp += static_cast<uint32_t>(samplers);
        descSlot.totalSetsUsed += 1u;
        descSlot.totalResUsed += static_cast<uint32_t>(resources);
        descSlot.totalSmpUsed += static_cast<uint32_t>(samplers);
        return result;
    }

    BackendCompileResult VulkanFrameContext::OnCompileGraph(BackendFrameSlot                        slot,
                                                            std::shared_ptr<const FrozenFrameGraph> graph,
                                                            const ResolvedFrameGraphHandles        &resolved,
                                                            const FrameGraphAnalysis               &analysis)
    {
        VulkanGraphResources *reusable = slot.slot < ctxState->slotGraphResources.size() ? ctxState->slotGraphResources[slot.slot].get() : nullptr;
        auto                  result   = ctxState->compiler->Compile(std::move(graph), *this, slot, resolved, analysis, reusable);
        if (auto *error = std::get_if<FrameError>(&result)) {
            return std::move(*error);
        }
        if (std::holds_alternative<FrameNoWork>(result)) {
            return FrameNoWork{};
        }
        auto  plan = std::move(std::get<std::unique_ptr<VulkanCompiledFrame>>(result));
        auto *raw  = plan.get();
        return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
    }

    FrameOperationResult VulkanFrameContext::OnRecordReadbacks(uint32_t                              slotIndex,
                                                               std::span<const PreparedReadbackCopy> copies,
                                                               CommandBufferPtr                     &outCommandBuffer,
                                                               std::vector<RefObject *>             &extraPins) noexcept
    {
        (void)extraPins;
        if (slotIndex >= ctxState->ownerSlots.size()) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid Vulkan readback slot index"};
        }
        if (copies.empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Readback copy list is empty"};
        }

        auto &dev   = vkBackend.GetVulkanDevice();
        auto &owner = ctxState->ownerSlots[slotIndex];

        for (const auto &copy : copies) {
            if (!copy.dstStaging || copy.dstStaging->GetDevice() != &dev) {
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "Readback staging buffer belongs to another device"};
            }
            if (copy.kind == ReadbackKind::BUFFER) {
                if (!copy.srcBuffer || copy.srcBuffer->GetDevice() != &dev) {
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Readback source buffer belongs to another device"};
                }
            } else if (copy.kind == ReadbackKind::IMAGE) {
                if (!copy.srcImage || copy.srcImage->GetDevice() != &dev) {
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Readback source image belongs to another device"};
                }
            } else {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unsupported readback kind"};
            }
        }

        const auto &fn = dev.GetDeviceFn();
        if (!owner.readbackPool) {
            const uint32_t gfxFamily = dev.GetQueueFamilyIndex(QueueType::GRAPHICS);
            auto           pool      = std::make_unique<VulkanCommandPool>(
                dev, gfxFamily, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
            if (!pool->Init()) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to create Vulkan readback command pool"};
            }
            CommandBuffer *cmdBuf = pool->Allocate();
            if (!cmdBuf) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate Vulkan readback command buffer"};
            }
            owner.readbackPool      = std::move(pool);
            owner.readbackCmd       = cmdBuf;
            owner.readbackPoolDirty = false;
        } else if (owner.readbackPoolDirty) {
            if (const VkResult resetRes = fn.vkResetCommandPool(dev.GetNativeHandle(), owner.readbackPool->GetNativeHandle(), 0u);
                resetRes != VK_SUCCESS) {
                return VulkanFrameError(resetRes, FrameErrorCode::ENCODE_FAILED);
            }
            owner.readbackPoolDirty = false;
        }
        if (!owner.readbackCmd) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Vulkan readback command buffer unavailable"};
        }
        owner.readbackPoolDirty = true;

        const VkCommandBuffer    cmd = static_cast<VulkanCommandBuffer *>(owner.readbackCmd)->GetNativeHandle();
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (const VkResult begun = fn.vkBeginCommandBuffer(cmd, &begin); begun != VK_SUCCESS) {
            return VulkanFrameError(begun, FrameErrorCode::ENCODE_FAILED);
        }

        struct ReadbackImageTransition {
            VkImage            image          = VK_NULL_HANDLE;
            VkImageAspectFlags aspect         = VK_IMAGE_ASPECT_COLOR_BIT;
            uint32_t           mipLevel       = 0;
            uint32_t           arrayLayer     = 0;
            VkImageLayout      originalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        };

        SmallVector<VkBufferMemoryBarrier2, 8>  preBufBarriers;
        SmallVector<VkImageMemoryBarrier2, 8>   preImgBarriers;
        SmallVector<ReadbackImageTransition, 8> imageTransitions;

        for (const auto &copy : copies) {
            if (copy.kind == ReadbackKind::BUFFER) {
                VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                bb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT |
                                  (copy.knownBufferState == CopyBufferState::HOST_WRITE ? VK_PIPELINE_STAGE_2_HOST_BIT : VK_PIPELINE_STAGE_2_NONE);
                bb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT |
                                   (copy.knownBufferState == CopyBufferState::HOST_WRITE ? VK_ACCESS_2_HOST_WRITE_BIT : VK_ACCESS_2_NONE);
                bb.dstStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                bb.dstAccessMask       = VK_ACCESS_2_TRANSFER_READ_BIT;
                bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                bb.buffer              = static_cast<VulkanBuffer *>(copy.srcBuffer)->GetNativeHandle();
                bb.offset              = copy.srcOffset;
                bb.size                = copy.byteSize;
                preBufBarriers.push_back(bb);
            } else {
                auto                  *vkImg         = static_cast<VulkanImage *>(copy.srcImage);
                const VkImage          nativeImg     = vkImg->GetNativeHandle();
                const VkImageAspectFlags barrierAspect = InferImageAspectFlags(vkImg->GetVkFormat(), false);
                const VkImageLayout    oldLayout     = FromImageLayout(copy.knownImageLayout);

                bool alreadyTransitioned = false;
                for (const auto &tr : imageTransitions) {
                    if (tr.image == nativeImg && tr.mipLevel == copy.mipLevel && tr.arrayLayer == copy.arrayLayer) {
                        alreadyTransitioned = true;
                        break;
                    }
                }
                if (!alreadyTransitioned) {
                    imageTransitions.push_back({nativeImg, barrierAspect, copy.mipLevel, copy.arrayLayer, oldLayout});
                    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                    ib.srcStageMask        = (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT
                                                                                       : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    ib.srcAccessMask       = (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) ? VK_ACCESS_2_NONE : VK_ACCESS_2_MEMORY_WRITE_BIT;
                    ib.dstStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                    ib.dstAccessMask       = VK_ACCESS_2_TRANSFER_READ_BIT;
                    ib.oldLayout           = oldLayout;
                    ib.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    ib.image               = nativeImg;
                    ib.subresourceRange    = {barrierAspect, copy.mipLevel, 1u, copy.arrayLayer, 1u};
                    preImgBarriers.push_back(ib);
                }
            }
        }

        if (!preBufBarriers.empty() || !preImgBarriers.empty()) {
            VkDependencyInfo preDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            preDep.bufferMemoryBarrierCount = static_cast<uint32_t>(preBufBarriers.size());
            preDep.pBufferMemoryBarriers    = preBufBarriers.empty() ? nullptr : preBufBarriers.data();
            preDep.imageMemoryBarrierCount  = static_cast<uint32_t>(preImgBarriers.size());
            preDep.pImageMemoryBarriers     = preImgBarriers.empty() ? nullptr : preImgBarriers.data();
            VulkanSync::CmdPipelineBarrier(dev, cmd, preDep);
        }

        for (const auto &copy : copies) {
            const VkBuffer dstBuf = static_cast<VulkanBuffer *>(copy.dstStaging)->GetNativeHandle();
            if (copy.kind == ReadbackKind::BUFFER) {
                const VkBufferCopy region{copy.srcOffset, copy.dstOffset, copy.byteSize};
                fn.vkCmdCopyBuffer(cmd, static_cast<VulkanBuffer *>(copy.srcBuffer)->GetNativeHandle(), dstBuf, 1u, &region);
            } else {
                auto             *vkImg = static_cast<VulkanImage *>(copy.srcImage);
                VkBufferImageCopy region{};
                region.bufferOffset      = copy.dstOffset;
                region.bufferRowLength   = copy.rowTexels;
                region.bufferImageHeight = 0u;
                region.imageSubresource.aspectMask =
                    copy.imageAspect ? FromAspectFlags(copy.imageAspect) : InferImageAspectFlags(vkImg->GetVkFormat(), true);
                region.imageSubresource.mipLevel       = copy.mipLevel;
                region.imageSubresource.baseArrayLayer = copy.arrayLayer;
                region.imageSubresource.layerCount     = 1u;
                region.imageOffset                     = {0, 0, 0};
                region.imageExtent                     = {copy.imageExtent.width, copy.imageExtent.height, copy.imageExtent.depth};
                fn.vkCmdCopyImageToBuffer(cmd, vkImg->GetNativeHandle(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstBuf, 1u, &region);
            }
        }

        SmallVector<VkBufferMemoryBarrier2, 8> postBufBarriers;
        SmallVector<VkImageMemoryBarrier2, 8>  postImgBarriers;

        for (const auto &copy : copies) {
            VkBufferMemoryBarrier2 dstBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            dstBarrier.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
            dstBarrier.srcAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            dstBarrier.dstStageMask        = VK_PIPELINE_STAGE_2_HOST_BIT;
            dstBarrier.dstAccessMask       = VK_ACCESS_2_HOST_READ_BIT;
            dstBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            dstBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            dstBarrier.buffer              = static_cast<VulkanBuffer *>(copy.dstStaging)->GetNativeHandle();
            dstBarrier.offset              = copy.dstOffset;
            dstBarrier.size                = copy.byteSize;
            postBufBarriers.push_back(dstBarrier);

            if (copy.kind == ReadbackKind::BUFFER) {
                VkBufferMemoryBarrier2 srcBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                srcBarrier.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                srcBarrier.srcAccessMask       = VK_ACCESS_2_NONE;
                srcBarrier.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                srcBarrier.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                srcBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                srcBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                srcBarrier.buffer              = static_cast<VulkanBuffer *>(copy.srcBuffer)->GetNativeHandle();
                srcBarrier.offset              = copy.srcOffset;
                srcBarrier.size                = copy.byteSize;
                postBufBarriers.push_back(srcBarrier);
            }
        }

        for (const auto &tr : imageTransitions) {
            if (tr.originalLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                continue;
            }
            VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask  = VK_PIPELINE_STAGE_2_COPY_BIT;
            ib.srcAccessMask = VK_ACCESS_2_NONE;
            if (tr.originalLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                ib.dstStageMask  = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
                ib.dstAccessMask = VK_ACCESS_2_NONE;
            } else {
                ib.dstStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
            ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ib.newLayout           = tr.originalLayout;
            ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image               = tr.image;
            ib.subresourceRange    = {tr.aspect, tr.mipLevel, 1u, tr.arrayLayer, 1u};
            postImgBarriers.push_back(ib);
        }

        if (!postBufBarriers.empty() || !postImgBarriers.empty()) {
            VkDependencyInfo postDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            postDep.bufferMemoryBarrierCount = static_cast<uint32_t>(postBufBarriers.size());
            postDep.pBufferMemoryBarriers    = postBufBarriers.empty() ? nullptr : postBufBarriers.data();
            postDep.imageMemoryBarrierCount  = static_cast<uint32_t>(postImgBarriers.size());
            postDep.pImageMemoryBarriers     = postImgBarriers.empty() ? nullptr : postImgBarriers.data();
            VulkanSync::CmdPipelineBarrier(dev, cmd, postDep);
        }

        if (const VkResult ended = fn.vkEndCommandBuffer(cmd); ended != VK_SUCCESS) {
            return VulkanFrameError(ended, FrameErrorCode::ENCODE_FAILED);
        }

        outCommandBuffer = owner.readbackCmd;
        return FrameOperationComplete{};
    }

    FrameRecordResult VulkanFrameContext::RecordPrimary(EncodingSession &session, uint32_t encodeWorkers)
    {
        auto          &dev     = vkBackend.GetVulkanDevice();
        const auto    &fn      = dev.GetDeviceFn();
        auto          &plan    = *session.plan;
        auto          &profile = session.profile;
        const uint32_t slotIdx = plan.reservation.identity.slot.slot;
        auto          &owner   = ctxState->ownerSlots[slotIdx];

        if (const VkResult resetRes = fn.vkResetCommandPool(dev.GetNativeHandle(), owner.primaryPool->GetNativeHandle(), 0u);
            resetRes != VK_SUCCESS) {
            return VulkanFrameError(resetRes, FrameErrorCode::ENCODE_FAILED);
        }

        CommandBuffer           *rhi    = owner.primaryCmd;
        const VkCommandBuffer    native = static_cast<VulkanCommandBuffer *>(rhi)->GetNativeHandle();
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (const VkResult begun = fn.vkBeginCommandBuffer(native, &begin); begun != VK_SUCCESS) {
            return VulkanFrameError(begun, FrameErrorCode::ENCODE_FAILED);
        }
        if (profile) {
            fn.vkCmdResetQueryPool(native, profile->pool, 0u, profile->queryCount);
            fn.vkCmdWriteTimestamp(native, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profile->pool, 0u);
        }
        plan.encoder->Encode(dev, native, session.fragments);
        if (profile) {
            fn.vkCmdWriteTimestamp(native, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profile->pool, 1u);
        }
        const VkResult ended = fn.vkEndCommandBuffer(native);
        if (ended != VK_SUCCESS) {
            return VulkanFrameError(ended, FrameErrorCode::ENCODE_FAILED);
        }

        FrameRecordingInputs inputs;
        inputs.commands = {rhi};
        inputs.profile  = std::move(profile);
        {
            const auto  poolStats = dev.GetTransientPool().GetStats();
            const auto  gfxPso    = dev.GetFramePipelineCache().GetStats();
            const auto  cmpPso    = dev.GetFrameComputePipelineCache().GetStats();
            const auto  rpStats   = dev.GetRenderPassCache().GetStats();
            const auto  fbStats   = dev.GetFramebufferCache().GetStats();
            const auto &descSlot  = ctxState->descSlots[slotIdx];
            PopulateCommonFrameGraphTelemetry(*plan.graph, plan.livePasses, plan.resources, poolStats, inputs.telemetry);
            inputs.telemetry.barriers                = plan.encoder->totalBarrierCount;
            inputs.telemetry.encodeWorkers           = std::max(1u, encodeWorkers);
            inputs.telemetry.encodeTasks             = static_cast<uint32_t>(plan.encodeTasks.size());
            inputs.telemetry.encodeBatches           = std::max<uint32_t>(1u, static_cast<uint32_t>(plan.encodeTasks.size()));
            inputs.telemetry.encodeSerialFallback    = inputs.telemetry.encodeWorkers > 1u && plan.encodeTasks.size() <= 1u;
            inputs.telemetry.psoHits                 = gfxPso.hits + cmpPso.hits;
            inputs.telemetry.psoMisses               = gfxPso.misses + cmpPso.misses;
            inputs.telemetry.renderPassHits          = rpStats.hits;
            inputs.telemetry.renderPassMisses        = rpStats.misses;
            inputs.telemetry.framebufferHits         = fbStats.hits;
            inputs.telemetry.framebufferMisses       = fbStats.misses;
            inputs.telemetry.framebufferEntries      = static_cast<uint32_t>(fbStats.entries);
            inputs.telemetry.resourceDescriptorsUsed = descSlot.totalResUsed;
            inputs.telemetry.samplerDescriptorsUsed  = descSlot.totalSmpUsed;
            inputs.telemetry.descriptorSetsUsed      = descSlot.totalSetsUsed;
            inputs.telemetry.mergedRenderPasses      = plan.mergedRenderPasses;
            inputs.telemetry.mergedSubpasses         = plan.mergedSubpasses;
            inputs.telemetry.memorylessImages        = plan.memorylessImages;
            inputs.telemetry.memorylessSavedBytes    = plan.memorylessSavedBytes;
            inputs.telemetry.elidedStoreOps          = plan.elidedStoreOps;
            inputs.telemetry.bindingGroupCacheHits   = plan.bindingGroupCacheHits;
            inputs.telemetry.bindingGroupCacheMisses = plan.bindingGroupCacheMisses;
            inputs.telemetry.nativeObjectsCreated    = plan.nativeObjectsCreated + owner.encodeNativeCreated;
            inputs.telemetry.uploadPayloadBytes      = GetSlotUploadPayloadBytes(slotIdx);
            inputs.telemetry.uploadCopyBytes         = GetSlotUploadCopyBytes(slotIdx);
            inputs.telemetry.ringHighWaterBytes      = GetUploadRingHighWaterBytes();
        }
        inputs.payload = std::make_shared<VulkanFramePayload>(
            VulkanFramePayload{std::move(plan.resources), std::move(plan.encoder), std::move(session.laneSet)});
        inputs.receipt = {std::move(plan.graph), std::move(plan.livePasses)};
        return FinishPlanRecording(plan.reservation, std::move(inputs));
    }

    FrameDispatchResult VulkanFrameContext::OnDispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled,
                                                             const RenderWorkerPool                *workerPool) noexcept
    {
        if (!MatchesIssuedPlan(compiled)) {
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot"};
        }
        auto *plan    = static_cast<VulkanCompiledFrame *>(compiled.get());
        auto  started = BeginEncoding(plan->reservation);
        if (std::holds_alternative<FrameError>(started)) {
            return started;
        }
        auto batch    = std::make_shared<EncodingSession>();
        batch->ticket = std::get<EncodingTicket>(started);
        batch->plan.reset(static_cast<VulkanCompiledFrame *>(compiled.release()));
        const uint32_t slotIdx = batch->ticket.frame.slot.slot;
        ClearIssuedPlan(slotIdx);
        const auto ticket = batch->ticket;

        auto &dev = vkBackend.GetVulkanDevice();
        if (ctxState->gpuProfiling) {
            batch->profile = std::make_shared<VulkanProfile>(dev);
            if (auto error = batch->profile->Init(ctxState->querySlots[slotIdx], vkBackend.GetTimestampMask(), vkBackend.GetTimestampPeriod(), *plan,
                                                  ctxState->ownerSlots[slotIdx].encodeNativeCreated)) {
                PublishEncoding(ticket, *error);
                return ticket;
            }
            plan->encoder->profilePool       = batch->profile->pool;
            plan->encoder->profileQuerySlots = batch->profile->querySlots;
        }

        const bool useParallel = workerPool != nullptr && workerPool->GetWorkerCount() > 1u && plan->encodeTasks.size() > 1u &&
                                 dev.GetDeviceFn().vkCmdExecuteCommands != nullptr;
        if (!useParallel) {
            batch->encodeWorkers = 1u;
            PublishEncoding(ticket, RecordPrimary(*batch, 1u));
            return ticket;
        }

        const uint32_t workerCount = workerPool->GetWorkerCount();
        const uint64_t poolGen     = workerPool->GetGeneration();
        if (!ctxState->activeLaneSet || ctxState->activeLaneSet->poolGeneration != poolGen || ctxState->activeLaneSet->workerCount != workerCount) {
            if (ctxState->activeLaneSet) {
                const uint64_t allocated = vkBackend.GetTimelineRegistry().GetAllocated(GetTimelineId());
                if (allocated > CompletedValue()) {
                    RetireSet retire;
                    retire.points.push_back(SyncPoint{GetTimelineId(), allocated});
                    vkBackend.EnqueueRetire(std::move(retire), [old = std::move(ctxState->activeLaneSet)]() mutable { old.reset(); });
                } else {
                    ctxState->activeLaneSet.reset();
                }
            }
            auto newSet            = std::make_shared<VulkanLaneSet>();
            newSet->poolGeneration = poolGen;
            newSet->workerCount    = workerCount;
            newSet->workerLanes.resize(workerCount);
            const uint32_t inflight = GetInflightFrames();
            for (auto &lane : newSet->workerLanes) {
                lane.perSlot.resize(inflight);
            }
            ctxState->activeLaneSet = std::move(newSet);
        }

        // Pre-initialize secondary command pools for this slot on owner thread so workers are 100% lock-free.
        const uint32_t gfxFamily = dev.GetQueueFamilyIndex(QueueType::GRAPHICS);
        for (uint32_t w = 0; w < workerCount; ++w) {
            auto &part = ctxState->activeLaneSet->workerLanes[w].perSlot[slotIdx];
            if (!part.pool) {
                part.pool = std::make_unique<VulkanCommandPool>(dev, gfxFamily, VK_COMMAND_BUFFER_LEVEL_SECONDARY,
                                                                VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
                if (!part.pool->Init()) {
                    PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize Vulkan worker secondary command pool"});
                    return ticket;
                }
                ++ctxState->ownerSlots[slotIdx].encodeNativeCreated;
            }
        }

        batch->encodeWorkers = std::min<uint32_t>(static_cast<uint32_t>(plan->encodeTasks.size()), workerCount);
        batch->laneSet       = ctxState->activeLaneSet;

        if (auto error = DispatchParallelBatch(
                *workerPool, GetMaxRecordingsPerSlot(), batch, plan->encodeTasks.size(), [this]() { NotifyCompletionCallback(); },
                "Vulkan encode task/recording budget exceeded", "Vulkan dispatcher rejected the batch",
                [this](EncodingSession &session, uint32_t task, const RenderWorkerContext &workerCtx) {
                    return ctxState->EncodeSecondaryTask(vkBackend.GetVulkanDevice(), session, task, workerCtx);
                })) {
            PublishEncoding(ticket, std::move(*error));
            return ticket;
        }
        ctxState->sessions[slotIdx] = std::move(batch);
        return ticket;
    }

    FrameCollectResult VulkanFrameContext::OnPollEncode(const EncodingTicket &ticket) noexcept
    {
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < ctxState->sessions.size()) {
            if (PollParallelBatch(
                    ctxState->sessions[slotIdx], ticket,
                    [this](EncodingSession &session) { return RecordPrimary(session, session.encodeWorkers); },
                    [this](const EncodingTicket &t, FrameRecordResult r) { PublishEncoding(t, std::move(r)); },
                    [this](const EncodingTicket &t) { PublishCancelledEncoding(t); })) {
                return FramePending{};
            }
        }
        return TryCollectPublishedEncode(ticket);
    }

    FrameOperationResult VulkanFrameContext::OnCancelEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto valid = ValidateCancelTicket(ticket); std::holds_alternative<FrameError>(valid)) {
            return valid;
        }
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < ctxState->sessions.size() && ctxState->sessions[slotIdx] && ctxState->sessions[slotIdx]->ticket == ticket) {
            auto session = std::move(ctxState->sessions[slotIdx]);
            session->cancelled.store(true, std::memory_order_release);
            DrainParallelBatch(session);
            std::optional<FrameError> encodeFailure;
            if (auto *err = FindEncodingFailure(session->errors)) {
                encodeFailure = std::move(*err);
            }
            // Release plan/profile synchronously on coordinator so borrowers drop before returning.
            session->plan.reset();
            session->profile.reset();
            session->laneSet.reset();
            session.reset();
            if (encodeFailure) {
                ObserveFailure(*encodeFailure);
                PublishEncoding(ticket, std::move(*encodeFailure));
            } else {
                PublishCancelledEncoding(ticket);
            }
            return FrameOperationComplete{};
        }
        return CancelPublishedEncode(ticket);
    }

    void VulkanFrameContext::OnBeforeQueueSubmit(uint32_t                             slotIndex,
                                                 uint64_t                             timelineValue,
                                                 SubmitInfo                          &submission,
                                                 std::span<const SurfacePresentItem>  /*presents*/,
                                                 std::span<SwapChain *const>          /*presentSwapChains*/,
                                                 std::span<const uint64_t>            /*presentSerials*/,
                                                 std::vector<CounterPtr<RefObject>>  &extraPins,
                                                 std::vector<uint8_t>                &/*handledPresents*/) noexcept
    {
        // Caller (RhiFrameContextBase::Submit) holds graphicsQueueMutex; drain leaf qfotListMutex.
        auto &dev   = vkBackend.GetVulkanDevice();
        auto &owner = ctxState->ownerSlots[slotIndex];
        vkBackend.DrainPendingUploadSyncForGraphics(owner.stagedUploadSync);

        if (owner.stagedUploadSync.waitUploadTimelineValue > 0u && owner.stagedUploadSync.uploadTimelineSema) {
            submission.waitSemaphores.push_back(
                {owner.stagedUploadSync.uploadTimelineSema.Get(), owner.stagedUploadSync.waitUploadTimelineValue, PipelineStageBit::TOP});
            extraPins.emplace_back(owner.stagedUploadSync.uploadTimelineSema.Get());
        }

        if (!owner.stagedUploadSync.bufAcquires.empty() || !owner.stagedUploadSync.imgAcquires.empty()) {
            const uint32_t           transferFamily = dev.GetQueueFamilyIndex(QueueType::TRANSFER);
            const uint32_t           gfxFamily      = dev.GetQueueFamilyIndex(QueueType::GRAPHICS);
            const auto              &fn             = dev.GetDeviceFn();
            VkCommandBuffer          acqCmd         = static_cast<VulkanCommandBuffer *>(owner.qfotAcquireCmd)->GetNativeHandle();
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags       = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            bool recordedQfot = false;
            if (fn.vkBeginCommandBuffer(acqCmd, &begin) == VK_SUCCESS) {
                RecordVulkanQfotAcquires(dev, acqCmd, transferFamily, gfxFamily, owner.stagedUploadSync.bufAcquires,
                                         owner.stagedUploadSync.imgAcquires);
                if (fn.vkEndCommandBuffer(acqCmd) == VK_SUCCESS) {
                    submission.commandBuffers.insert(submission.commandBuffers.begin(), owner.qfotAcquireCmd);
                    for (const auto &ba : owner.stagedUploadSync.bufAcquires) {
                        extraPins.emplace_back(ba.buffer.Get());
                    }
                    for (const auto &ia : owner.stagedUploadSync.imgAcquires) {
                        extraPins.emplace_back(ia.image.Get());
                    }
                    recordedQfot = true;
                }
            }
            if (!recordedQfot) {
                VulkanPendingGraphicsUploadSync restore;
                restore.bufAcquires.swap(owner.stagedUploadSync.bufAcquires);
                restore.imgAcquires.swap(owner.stagedUploadSync.imgAcquires);
                vkBackend.RestorePendingUploadSyncFromGraphics(restore);
            }
        }

        if (ctxState->contextTimelineSema) {
            submission.signalSemaphores.push_back({ctxState->contextTimelineSema.Get(), timelineValue, PipelineStageBit::BOTTOM});
            extraPins.emplace_back(ctxState->contextTimelineSema.Get());
        }
    }

    void VulkanFrameContext::OnQueueSubmitOutcome(uint32_t slotIndex, bool submitted) noexcept
    {
        if (slotIndex >= ctxState->ownerSlots.size()) {
            return;
        }
        auto &owner = ctxState->ownerSlots[slotIndex];
        if (!submitted) {
            vkBackend.RestorePendingUploadSyncFromGraphics(owner.stagedUploadSync);
        }
        owner.stagedUploadSync.bufAcquires.clear();
        owner.stagedUploadSync.imgAcquires.clear();
        owner.stagedUploadSync.uploadTimelineSema      = {};
        owner.stagedUploadSync.waitUploadTimelineValue = 0;
    }

    void VulkanFrameContext::OnWaitIdleContext() noexcept
    {
        auto &dev = vkBackend.GetVulkanDevice();
        if (ctxState->contextTimelineSema) {
            const auto liveGet = dev.GetDeviceFn().vkGetSemaphoreCounterValue;
            uint64_t   curGfx  = 0;
            if (liveGet &&
                liveGet(dev.GetNativeHandle(), static_cast<VulkanSemaphore *>(ctxState->contextTimelineSema.Get())->GetNativeHandle(), &curGfx) ==
                    VK_SUCCESS &&
                curGfx > 0u) {
                NotifyGpuTimelineCompleted(curGfx);
            }
        }
    }

    bool VulkanFrameContext::OnSetGpuProfilingEnabled(bool enabled) noexcept
    {
        if (enabled && !vkBackend.GetTimestampMask()) {
            return false;
        }
        ctxState->gpuProfiling = enabled;
        return true;
    }

    bool VulkanFrameContext::OnIsGpuProfilingEnabled() const noexcept
    {
        return ctxState->gpuProfiling;
    }

} // namespace sky::aurora
