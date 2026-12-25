#include <rdg/VulkanRenderBackend.h>

#include "VulkanBindingBackend.h"
#include "VulkanBindlessTable.h"
#include "VulkanDescriptorHeapLayout.h"
#include "VulkanDeviceCapabilities.h"
#include "VulkanFrameCompiler.h"
#include "VulkanFramebufferCache.h"
#include "VulkanGraphResources.h"
#include "VulkanRenderPassCache.h"
#include <VulkanBuffer.h>
#include <VulkanCommandPool.h>
#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanInstance.h>
#include <VulkanQueue.h>
#include <VulkanSemaphore.h>
#include <VulkanShader.h>
#include <algorithm>
#include <atomic>
#include <common/BackendValidationUtils.h>
#include <common/FrameEncodingDispatcher.h>
#include <core/logger/Logger.h>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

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

            // Pool is owned by the per-slot VulkanQuerySlot and outlives submission retirement.
            std::optional<FrameError> Init(VulkanQuerySlot &slot, uint64_t cachedMask, double cachedPeriod, const VulkanCompiledFrame &plan)
            {
                const auto &fn = device.GetDeviceFn();
                if (!fn.vkCreateQueryPool || !fn.vkDestroyQueryPool || !fn.vkCmdResetQueryPool || !fn.vkCmdWriteTimestamp ||
                    !fn.vkGetQueryPoolResults)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan timestamp entry points unavailable"};
                if (!cachedMask)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Graphics queue has no timestamp support"};
                mask               = cachedMask;
                period             = cachedPeriod;
                const auto &passes = plan.graph->GetData().passes;
                if (passes.size() > 4096)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Profiling supports at most 4096 graph passes"};
                querySlots.assign(passes.size(), UINT32_MAX);
                for (const auto pass : plan.livePasses) {
                    std::string label;
                    if (const auto *raster = std::get_if<FrameRasterPass>(&passes[pass]))
                        label = raster->profileLabel.empty() ? "raster" : raster->profileLabel;
                    else if (const auto *copy = std::get_if<BufferCopyPass>(&passes[pass]); copy && !copy->profileLabel.empty())
                        label = copy->profileLabel;
                    else if (const auto *imgCopy = std::get_if<BufferImageCopyPass>(&passes[pass]); imgCopy && !imgCopy->profileLabel.empty())
                        label = imgCopy->profileLabel;
                    else if (const auto *clear = std::get_if<ClearImagePass>(&passes[pass]); clear && !clear->profileLabel.empty())
                        label = clear->profileLabel;
                    else if (const auto *compute = std::get_if<FrameComputePass>(&passes[pass]); compute && !compute->profileLabel.empty())
                        label = compute->profileLabel;
                    else if (const auto *custom = std::get_if<FrameCustomPass>(&passes[pass]); custom && !custom->profileLabel.empty())
                        label = custom->profileLabel;
                    else
                        continue;
                    const uint32_t denseSlot = 2 + 2 * static_cast<uint32_t>(profile.intervals.size());
                    querySlots[pass]         = denseSlot;
                    profile.intervals.push_back({pass, std::move(label), 0});
                }
                queryCount = 2 + 2 * static_cast<uint32_t>(profile.intervals.size());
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
                    if (created != VK_SUCCESS)
                        return VulkanFrameError(created, FrameErrorCode::OUT_OF_MEMORY);
                    slot.capacity = allocated;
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
                if (status != VK_SUCCESS)
                    return VulkanFrameError(status, FrameErrorCode::INVALID_STATE);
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

        struct PendingBufferAcquire {
            BufferPtr buffer;
            uint64_t  offset = 0;
            uint64_t  size   = 0;
        };

        struct PendingImageAcquire {
            ImagePtr      image;
            VkImageLayout newLayout  = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            uint32_t      mipLevel   = 0;
            uint32_t      arrayLayer = 0;
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        };

        struct InFlightUpload {
            uint64_t                           timelineValue = 0;
            uint64_t                           uploadSerial  = 0;
            BufferPtr                          staging;
            std::unique_ptr<VulkanCommandPool> pool;
            std::vector<BufferPtr>             dstBuffers;
            std::vector<ImagePtr>              dstImages;
        };

        class AcquireCommandPin final : public RefObject {
        public:
            std::unique_ptr<VulkanCommandPool> pool;
            std::vector<BufferPtr>             buffers;
            std::vector<ImagePtr>              images;
        };

        VkImageLayout TargetUploadedImageLayout(const BackendImageDesc &desc) noexcept
        {
            if (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED))
                return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC))
                return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }
    } // namespace

    struct VulkanRenderBackend::EncodingSession : FrameEncodingBatch<VulkanCompiledFrame, VkCommandBuffer, VulkanProfile> {
        uint32_t encodeWorkers = 1;
    };

    struct VulkanRenderBackend::State {
        struct Descriptors {
            VkDescriptorPool             pool      = VK_NULL_HANDLE;
            uint32_t                     resources = 0, samplers = 0, sets = 0;
            uint32_t                     heapResBase   = 0;
            uint32_t                     heapResBudget = 0;
            uint32_t                     heapSmpBase   = 0;
            uint32_t                     heapSmpBudget = 0;
            std::vector<VkDescriptorSet> allocated;
        };
        struct CompileCheckpoint {
            uint32_t resources = 0, samplers = 0, sets = 0;
            size_t   allocated         = 0;
            size_t   seenSamplerTables = 0;
        };
        struct SlotSamplerCache {
            std::unordered_map<VulkanSamplerTableKey, uint32_t, VulkanSamplerTableKeyHash> tables;
            std::vector<VulkanSamplerTableKey>                                             order;
        };

        RenderBackendInit                                                           initInfo;
        std::vector<Descriptors>                                                    descriptors;
        std::vector<SlotSamplerCache>                                               samplerCaches;
        std::vector<CompileCheckpoint>                                              checkpoints;
        std::vector<VulkanQuerySlot>                                                querySlots;
        VulkanFrameHeapBindState                                                    unifiedHeapBind{};
        uint64_t                                                                    timestampMask   = 0;
        double                                                                      timestampPeriod = 0;
        std::shared_ptr<const IVulkanBindingBackend>                                bindingBackend;
        std::vector<std::vector<WorkerPartition<VulkanCommandPool, VkCommandBuffer>>> partitions;
        WorkerThreadAffinity                                                        workerAffinity;
        std::vector<std::unique_ptr<EncodingSession>>                               sessions;
        bool                                                                        gpuProfiling = false;

        // Async TRANSFER queue upload and OS-native timeline semaphore completion wakeup.
        SemaphorePtr                      graphicsTimeline;
        SemaphorePtr                      uploadTimeline;
        SemaphorePtr                      stopTimeline;
        std::atomic_uint64_t              graphicsTimelineSubmitted{0};
        std::atomic_uint64_t              uploadTimelineSubmitted{0};
        std::atomic_uint64_t              lastObservedUploadTimeline{0};
        uint64_t                          maxRetiredUploadSerial = 0;
        uint32_t                          lastUploadQueueFamily  = UINT32_MAX;
        std::atomic_bool                  stoppingWaiter{false};
        PFN_vkSignalSemaphore             pfnSignalSemaphore = nullptr;
        std::thread                       completionWaiter;
        std::mutex                        uploadMutex;
        std::vector<InFlightUpload>       inFlightUploads;
        std::vector<PendingBufferAcquire> pendingBufferAcquires;
        std::vector<PendingImageAcquire>  pendingImageAcquires;
        // Staged acquires belong to the active SubmitFrame call under frameMutex until TrySubmit succeeds.
        std::vector<PendingBufferAcquire> stagedBufAcquires;
        std::vector<PendingImageAcquire>  stagedImgAcquires;

        void AddOrReplaceBufferAcquireLocked(PendingBufferAcquire item)
        {
            for (auto &existing : pendingBufferAcquires) {
                if (existing.buffer.Get() == item.buffer.Get() && existing.offset == item.offset && existing.size == item.size)
                    return;
            }
            pendingBufferAcquires.push_back(std::move(item));
        }

        void AddOrReplaceImageAcquireLocked(PendingImageAcquire item)
        {
            for (auto &existing : pendingImageAcquires) {
                if (existing.image.Get() == item.image.Get() && existing.mipLevel == item.mipLevel &&
                    existing.arrayLayer == item.arrayLayer && existing.aspect == item.aspect) {
                    existing.newLayout = item.newLayout;
                    return;
                }
            }
            pendingImageAcquires.push_back(std::move(item));
        }

        void RestorePendingAcquiresLocked(std::vector<PendingBufferAcquire> &bufs, std::vector<PendingImageAcquire> &imgs)
        {
            for (auto &ba : bufs) {
                const bool exists = std::any_of(pendingBufferAcquires.begin(), pendingBufferAcquires.end(), [&](const PendingBufferAcquire &e) {
                    return e.buffer.Get() == ba.buffer.Get() && e.offset == ba.offset && e.size == ba.size;
                });
                if (!exists)
                    pendingBufferAcquires.push_back(std::move(ba));
            }
            for (auto &ia : imgs) {
                const bool exists = std::any_of(pendingImageAcquires.begin(), pendingImageAcquires.end(), [&](const PendingImageAcquire &e) {
                    return e.image.Get() == ia.image.Get() && e.mipLevel == ia.mipLevel && e.arrayLayer == ia.arrayLayer &&
                           e.aspect == ia.aspect;
                });
                if (!exists)
                    pendingImageAcquires.push_back(std::move(ia));
            }
            bufs.clear();
            imgs.clear();
        }

        bool Encode(VulkanDevice &device, EncodingSession &batch, uint32_t taskIndex, uint32_t worker)
        {
            if (batch.cancelled.load(std::memory_order_acquire))
                return true;
            const auto &slot      = batch.ticket.frame.slot;
            auto       &partition = partitions[slot.slot][worker];
            const auto &fn        = device.GetDeviceFn();
            auto        fail      = [&](VkResult status) {
                batch.errors[taskIndex] = VulkanFrameError(status, FrameErrorCode::ENCODE_FAILED);
                return false;
            };
            if (partition.sessionId != batch.ticket.sessionId) {
                const auto reset = fn.vkResetCommandPool(device.GetNativeHandle(), partition.pool->GetNativeHandle(), 0);
                if (reset != VK_SUCCESS)
                    return fail(reset);
                partition.sessionId = batch.ticket.sessionId;
                partition.issued    = 0;
            }
            const auto ordinal = partition.issued++;
            if (ordinal == partition.commands.size()) {
                VkCommandBufferAllocateInfo allocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                allocation.commandPool        = partition.pool->GetNativeHandle();
                allocation.level              = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
                allocation.commandBufferCount = 1;
                VkCommandBuffer command       = VK_NULL_HANDLE;
                const auto      status        = fn.vkAllocateCommandBuffers(device.GetNativeHandle(), &allocation, &command);
                if (status != VK_SUCCESS) {
                    --partition.issued;
                    return fail(status);
                }
                partition.commands.push_back(command);
            }
            const auto                              command = partition.commands[ordinal];
            const auto                             &task    = batch.plan->encodeTasks[taskIndex];
            const auto                             &pass    = batch.plan->rasterPasses[task.rasterPass];
            VkCommandBufferInheritanceInfo          inheritance{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
            VkCommandBufferInheritanceRenderingInfo rendering{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO};
            if (const auto *traditional = std::get_if<VulkanRenderPassInheritance>(&pass.inheritance))
                inheritance = traditional->GetInfo();
            else {
                rendering         = std::get<VulkanRenderingInheritance>(pass.inheritance).GetInfo();
                inheritance.pNext = &rendering;
            }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            VkCommandBufferInheritanceDescriptorHeapInfoEXT heapInheritance{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT};
            if (unifiedHeapBind.enabled) {
                heapInheritance.pSamplerHeapBindInfo  = unifiedHeapBind.samplerHeap.heapRange.address ? &unifiedHeapBind.samplerHeap : nullptr;
                heapInheritance.pResourceHeapBindInfo = unifiedHeapBind.resourceHeap.heapRange.address ? &unifiedHeapBind.resourceHeap : nullptr;
                heapInheritance.pNext                 = inheritance.pNext;
                inheritance.pNext                     = &heapInheritance;
            }
#endif
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags            = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
            begin.pInheritanceInfo = &inheritance;
            const auto begun       = fn.vkBeginCommandBuffer(command, &begin);
            if (begun != VK_SUCCESS)
                return fail(begun);
            batch.plan->encoder->EncodeFragment(fn, command, pass, task);
            const auto ended = fn.vkEndCommandBuffer(command);
            if (ended != VK_SUCCESS)
                return fail(ended);
            batch.fragments[taskIndex] = command;
            return true;
        }

        uint64_t RetireCompletedUploads(uint64_t completedTimelineVal)
        {
            std::vector<InFlightUpload> retired;
            uint64_t                    maxSerial = 0;
            {
                std::lock_guard lock(uploadMutex);
                auto            it = inFlightUploads.begin();
                while (it != inFlightUploads.end()) {
                    if (it->timelineValue <= completedTimelineVal) {
                        maxSerial = std::max(maxSerial, it->uploadSerial);
                        retired.push_back(std::move(*it));
                        it = inFlightUploads.erase(it);
                    } else {
                        ++it;
                    }
                }
                maxRetiredUploadSerial = std::max(maxRetiredUploadSerial, maxSerial);
            }
            retired.clear();
            return maxSerial;
        }
    };

    VulkanRenderBackend::VulkanRenderBackend(VulkanDevice &dev)
        : RhiRenderBackendBase(dev), device(dev), state(std::make_unique<State>())
    {
    }

    VulkanRenderBackend::~VulkanRenderBackend()
    {
        // Drain all borrowed parallel encoding batches before releasing pools.
        for (auto &sess : state->sessions) {
            if (sess) {
                sess->cancelled.store(true, std::memory_order_release);
                while (!sess->done.load(std::memory_order_acquire))
                    std::this_thread::yield();
                sess.reset();
            }
        }
        state->sessions.clear();

        // Stop OS-native timeline semaphore waiter thread cleanly via CPU signal.
        state->stoppingWaiter.store(true, std::memory_order_release);
        if (state->stopTimeline && state->pfnSignalSemaphore) {
            VkSemaphoreSignalInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            sig.semaphore = static_cast<VulkanSemaphore *>(state->stopTimeline.Get())->GetNativeHandle();
            sig.value     = 1;
            state->pfnSignalSemaphore(device.GetNativeHandle(), &sig);
        }
        if (state->completionWaiter.joinable())
            state->completionWaiter.join();

        OnWaitIdle();
        ShutdownBase();

        {
            std::lock_guard lock(state->uploadMutex);
            state->stagedBufAcquires.clear();
            state->stagedImgAcquires.clear();
            state->pendingBufferAcquires.clear();
            state->pendingImageAcquires.clear();
            state->inFlightUploads.clear();
        }
        state->partitions.clear();
        for (auto &query : state->querySlots)
            if (query.pool)
                device.GetDeviceFn().vkDestroyQueryPool(device.GetNativeHandle(), query.pool, nullptr);
        state->querySlots.clear();
        for (auto &desc : state->descriptors)
            if (desc.pool)
                device.GetDeviceFn().vkDestroyDescriptorPool(device.GetNativeHandle(), desc.pool, nullptr);
        state->descriptors.clear();
        state->graphicsTimeline = {};
        state->uploadTimeline   = {};
        state->stopTimeline     = {};
    }

    bool VulkanRenderBackend::InitBackend(const RenderBackendInit &init)
    {
        state->initInfo     = init;
        state->gpuProfiling = init.gpuProfiling;
        state->descriptors.resize(init.inflightFrames);
        state->samplerCaches.resize(init.inflightFrames);
        state->checkpoints.resize(init.inflightFrames);
        state->querySlots.resize(init.inflightFrames);
        state->partitions.resize(init.inflightFrames);
        state->sessions.resize(init.inflightFrames);

        // Populate AdapterInfo from Vulkan physical device properties & memory heaps.
        {
            const auto &instFn = device.GetVulkanInstance().GetInstanceFn();
            VkPhysicalDeviceProperties props{};
            instFn.vkGetPhysicalDeviceProperties(device.GetGpuHandle(), &props);
            auto &adapter    = MutableAdapterInfo();
            adapter.vendorId = props.vendorID;
            adapter.deviceId = props.deviceID;
            adapter.name     = props.deviceName;
            switch (props.deviceType) {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: adapter.type = AdapterType::DISCRETE; break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: adapter.type = AdapterType::INTEGRATED; break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: adapter.type = AdapterType::VIRTUAL; break;
            case VK_PHYSICAL_DEVICE_TYPE_CPU: adapter.type = AdapterType::SOFTWARE; break;
            default: adapter.type = AdapterType::UNKNOWN; break;
            }
            const auto &memProps = device.GetMemoryProperties();
            uint64_t    vram     = 0;
            for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
                if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                    vram += memProps.memoryHeaps[i].size;
            }
            adapter.dedicatedVideoMemory = vram;
        }

        // Cache graphics queue timestamp resolution.
        {
            const auto &instFn = device.GetVulkanInstance().GetInstanceFn();
            uint32_t    count  = 0;
            instFn.vkGetPhysicalDeviceQueueFamilyProperties(device.GetGpuHandle(), &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            instFn.vkGetPhysicalDeviceQueueFamilyProperties(device.GetGpuHandle(), &count, families.data());
            const auto family = device.GetQueueFamilyIndex(QueueType::GRAPHICS);
            if (family < count && families[family].timestampValidBits && families[family].timestampValidBits <= 64) {
                const auto bits        = families[family].timestampValidBits;
                state->timestampMask   = bits == 64 ? UINT64_MAX : (uint64_t{1} << bits) - 1;
                state->timestampPeriod = device.GetLimits().timestampPeriod;
            }
        }

        const auto &fn = device.GetDeviceFn();
        if (!device.IsDynamicRenderingEnabled()) {
            if (!fn.vkCreateRenderPass2 || !fn.vkDestroyRenderPass || !fn.vkCreateFramebuffer || !fn.vkDestroyFramebuffer ||
                !fn.vkCmdBeginRenderPass2 || !fn.vkCmdNextSubpass2 || !fn.vkCmdEndRenderPass2)
                return false;
        } else {
            if (!fn.vkCmdBeginRendering || !fn.vkCmdEndRendering)
                return false;
        }

        // Unify VK_EXT_descriptor_heap across persistent Bindless and N-slot per-frame transient ring.
        if (device.IsDescriptorHeapEnabled()) {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            auto *bindless = device.GetBindlessTable();
            if (bindless && bindless->GetCapability() == BindlessCapability::INDEX_HEAP) {
                const uint32_t neededRes =
                    static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, uint64_t(init.inflightFrames) * init.resourceDescriptors));
                const uint32_t neededSmp = static_cast<uint32_t>(
                    std::min<uint64_t>(UINT32_MAX, std::max<uint64_t>(uint64_t(init.inflightFrames) * init.samplerDescriptors, 1024u)));
                if (!bindless->EnsureTransientCapacity(neededRes, neededSmp))
                    return false;

                const auto &resLayout                                     = bindless->GetResourceHeapLayout();
                const auto &smpLayout                                     = bindless->GetSamplerHeapLayout();
                state->unifiedHeapBind.resourceHeap.heapRange             = {bindless->GetResourceHeapAddress(), resLayout.totalBytes};
                state->unifiedHeapBind.resourceHeap.reservedRangeOffset   = resLayout.reservedOffset;
                state->unifiedHeapBind.resourceHeap.reservedRangeSize     = resLayout.reservedSize;
                state->unifiedHeapBind.samplerHeap.heapRange              = {bindless->GetSamplerHeapAddress(), smpLayout.totalBytes};
                state->unifiedHeapBind.samplerHeap.reservedRangeOffset    = smpLayout.reservedOffset;
                state->unifiedHeapBind.samplerHeap.reservedRangeSize      = smpLayout.reservedSize;
                state->unifiedHeapBind.enabled                            = true;

                const uint32_t perSlotRes = bindless->TransientResourceCapacity() / init.inflightFrames;
                const uint32_t perSlotSmp = bindless->TransientSamplerCapacity() / init.inflightFrames;
                for (uint32_t i = 0; i < init.inflightFrames; ++i) {
                    state->descriptors[i].heapResBase   = bindless->TransientResourceBase() + i * perSlotRes;
                    state->descriptors[i].heapResBudget = std::min(init.resourceDescriptors, perSlotRes);
                    state->descriptors[i].heapSmpBase   = bindless->TransientSamplerBase() + i * perSlotSmp;
                    state->descriptors[i].heapSmpBudget = std::min(init.samplerDescriptors, perSlotSmp);
                }
            }
#endif
        }

        state->bindingBackend =
            device.IsDescriptorHeapEnabled() ? CreateVulkanDescriptorHeapBackend(device) : CreateVulkanDescriptorSetBackend(device);
        compiler = std::make_unique<VulkanGraphCompiler>(device, device.IsDynamicRenderingEnabled(), state->bindingBackend);

        // Create 64-bit Vulkan timeline semaphores and start OS-native completion waiter thread.
        state->graphicsTimeline = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0}));
        state->uploadTimeline   = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0}));
        state->stopTimeline     = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0}));
        if (!state->graphicsTimeline || !state->uploadTimeline || !state->stopTimeline)
            return false;

        if (fn.vkWaitSemaphores && fn.vkGetSemaphoreCounterValue && fn.vkSignalSemaphore) {
            const PFN_vkWaitSemaphores           pfnWaitSemaphores  = fn.vkWaitSemaphores;
            const PFN_vkGetSemaphoreCounterValue pfnGetCounterValue = fn.vkGetSemaphoreCounterValue;
            state->pfnSignalSemaphore                               = fn.vkSignalSemaphore;
            state->completionWaiter = std::thread([this, pfnWaitSemaphores, pfnGetCounterValue]() {
                VkDevice    nativeDev = device.GetNativeHandle();
                VkSemaphore gfxSema   = static_cast<VulkanSemaphore *>(state->graphicsTimeline.Get())->GetNativeHandle();
                VkSemaphore uplSema   = static_cast<VulkanSemaphore *>(state->uploadTimeline.Get())->GetNativeHandle();
                VkSemaphore stopSema  = static_cast<VulkanSemaphore *>(state->stopTimeline.Get())->GetNativeHandle();
                uint64_t    lastGfx   = 0;
                uint64_t    lastUpl   = 0;

                while (!state->stoppingWaiter.load(std::memory_order_acquire)) {
                    VkSemaphore semas[3]  = {gfxSema, uplSema, stopSema};
                    uint64_t    values[3] = {lastGfx + 1, lastUpl + 1, 1};
                    VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                    waitInfo.flags          = VK_SEMAPHORE_WAIT_ANY_BIT;
                    waitInfo.semaphoreCount = 3;
                    waitInfo.pSemaphores    = semas;
                    waitInfo.pValues        = values;

                    const VkResult waitRes = pfnWaitSemaphores(nativeDev, &waitInfo, UINT64_MAX);
                    if (state->stoppingWaiter.load(std::memory_order_acquire))
                        break;
                    if (waitRes != VK_SUCCESS && waitRes != VK_TIMEOUT) {
                        if (waitRes == VK_ERROR_DEVICE_LOST)
                            ObserveFailure(VulkanFrameError(waitRes, FrameErrorCode::DEVICE_LOST));
                        NotifyWakeup();
                        break;
                    }

                    uint64_t curGfx = lastGfx;
                    uint64_t curUpl = lastUpl;
                    if (pfnGetCounterValue(nativeDev, gfxSema, &curGfx) == VK_SUCCESS && curGfx > lastGfx) {
                        lastGfx = curGfx;
                        NotifyWakeup();
                    }
                    if (pfnGetCounterValue(nativeDev, uplSema, &curUpl) == VK_SUCCESS && curUpl > lastUpl) {
                        lastUpl = curUpl;
                        state->lastObservedUploadTimeline.store(curUpl, std::memory_order_release);
                        const uint64_t maxUploadSerial = state->RetireCompletedUploads(curUpl);
                        if (maxUploadSerial > 0)
                            OnUploadSerialCompleted(maxUploadSerial);
                        else
                            NotifyWakeup();
                    }
                }
            });
        }

        return true;
    }

    uint32_t VulkanRenderBackend::GetPlannedParallelWorkers() const noexcept
    {
        return std::min<uint32_t>(std::max<uint32_t>(1u, GetCapabilities().maxThreads), 8u);
    }

    uint32_t VulkanRenderBackend::GetMaxRecordings() const noexcept
    {
        return GetMaxRecordingsPerSlot();
    }

    bool VulkanRenderBackend::SetBackendGpuProfilingEnabled(bool enabled) noexcept
    {
        if (enabled && !state->timestampMask)
            return false;
        state->gpuProfiling = enabled;
        return true;
    }

    bool VulkanRenderBackend::IsBackendGpuProfilingEnabled() const noexcept
    {
        return state->gpuProfiling;
    }

    FrameOperationResult VulkanRenderBackend::ResetSlotResources(uint32_t slotIndex) noexcept
    {
        auto &partition = state->descriptors[slotIndex];
        if (partition.pool) {
            const auto status = device.GetDeviceFn().vkResetDescriptorPool(device.GetNativeHandle(), partition.pool, 0);
            if (status != VK_SUCCESS)
                return VulkanFrameError(status, FrameErrorCode::INVALID_STATE);
        }
        partition.resources = partition.samplers = partition.sets = 0;
        partition.allocated.clear();
        if (slotIndex < state->samplerCaches.size()) {
            state->samplerCaches[slotIndex].tables.clear();
            state->samplerCaches[slotIndex].order.clear();
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, VkDescriptorSet>
    VulkanRenderBackend::AllocateDescriptorSet(BackendFrameSlot slot, const Shader &shader, uint32_t set)
    {
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->descriptors.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (shader.GetDevice() != &device)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        const auto &native = static_cast<const VulkanShader &>(shader);
        const auto  layout = native.GetDescriptorSetLayout(set);
        if (!layout)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        uint64_t   resources = 0, samplers = 0;
        const auto found = native.GetBindingPlan().sets.find(set);
        if (found == native.GetBindingPlan().sets.end())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Physical descriptor set is absent from target binding plan"};
        for (const auto &binding : found->second.bindings)
            (binding.type == ShaderResourceType::SAMPLER ? samplers : resources) += binding.count;
        auto       &partition = state->descriptors[slot.slot];
        const auto &init      = state->initInfo;
        if (resources > init.resourceDescriptors - partition.resources || samplers > init.samplerDescriptors - partition.samplers ||
            partition.sets == init.descriptorSets)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan descriptor budget exhausted"};
        const auto &fn   = device.GetDeviceFn();
        auto        fail = [&](VkResult status) {
            auto error = VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
            ObserveFailure(error);
            return error;
        };
        if (!partition.pool) {
            std::vector<VkDescriptorPoolSize> sizes;
            if (init.samplerDescriptors)
                sizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, init.samplerDescriptors});
            if (init.resourceDescriptors)
                for (auto type : {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT})
                    sizes.push_back({type, init.resourceDescriptors});
            VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            info.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            info.maxSets       = init.descriptorSets;
            info.poolSizeCount = static_cast<uint32_t>(sizes.size());
            info.pPoolSizes    = sizes.data();
            const auto status  = fn.vkCreateDescriptorPool(device.GetNativeHandle(), &info, nullptr, &partition.pool);
            if (status != VK_SUCCESS)
                return fail(status);
        }
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool     = partition.pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts        = &layout;
        VkDescriptorSet result  = VK_NULL_HANDLE;
        const auto      status  = fn.vkAllocateDescriptorSets(device.GetNativeHandle(), &info, &result);
        if (status != VK_SUCCESS)
            return fail(status);
        partition.resources += static_cast<uint32_t>(resources);
        partition.samplers += static_cast<uint32_t>(samplers);
        ++partition.sets;
        partition.allocated.push_back(result);
        return result;
    }

    std::variant<FrameError, VulkanDescriptorHeapSlice>
    VulkanRenderBackend::AllocateDescriptorHeapSlice(BackendFrameSlot slot, uint32_t resourceCount, uint32_t samplerCount)
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->descriptors.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        const auto *bindless = device.GetBindlessTable();
        if (!device.IsDescriptorHeapEnabled() || !state->unifiedHeapBind.enabled || !bindless)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan unified VK_EXT_descriptor_heap is not enabled"};
        auto &partition = state->descriptors[slot.slot];
        if (resourceCount > partition.heapResBudget - partition.resources || samplerCount > partition.heapSmpBudget - partition.samplers)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan unified descriptor heap per-frame budget exhausted"};
        VulkanDescriptorHeapSlice slice{};
        slice.resourceBase   = partition.heapResBase + partition.resources;
        slice.samplerBase    = partition.heapSmpBase + partition.samplers;
        slice.resourceMapped = bindless->GetResourceHeapMapped();
        slice.samplerMapped  = bindless->GetSamplerHeapMapped();
        partition.resources += resourceCount;
        partition.samplers += samplerCount;
        return slice;
#else
        (void)slot;
        (void)resourceCount;
        (void)samplerCount;
        return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
    }

    std::variant<FrameError, uint32_t>
    VulkanRenderBackend::AcquireDescriptorHeapSamplerTable(BackendFrameSlot slot, std::span<const VkSamplerCreateInfo> infos)
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (auto err = ValidateAllocationSlot(slot))
            return std::move(*err);
        if (slot.slot >= state->descriptors.size())
            return FrameError{FrameErrorCode::STALE_LEASE};
        if (infos.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Empty Vulkan descriptor heap sampler table"};
        auto *bindless = device.GetBindlessTable();
        if (!device.IsDescriptorHeapEnabled() || !state->unifiedHeapBind.enabled || !bindless)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan unified VK_EXT_descriptor_heap is not enabled"};

        auto                 &partition = state->descriptors[slot.slot];
        auto                 &slotCache = state->samplerCaches[slot.slot];
        VulkanSamplerTableKey key       = VulkanSamplerTableKey::FromCreateInfos(infos);
        if (const auto it = slotCache.tables.find(key); it != slotCache.tables.end())
            return it->second;
        if (infos.size() > partition.heapSmpBudget - partition.samplers)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan unified descriptor heap per-frame budget exhausted"};
        auto acquired = bindless->AcquireSamplerTable(infos);
        if (auto *err = std::get_if<FrameError>(&acquired))
            return std::move(*err);
        const auto &span = std::get<VulkanSamplerTableSpan>(acquired);
        slotCache.tables.emplace(key, span.samplerBase);
        slotCache.order.push_back(std::move(key));
        partition.samplers += span.slotCount;
        return span.samplerBase;
#else
        (void)slot;
        (void)infos;
        return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
    }

    void VulkanRenderBackend::BeginCompileTransaction(BackendFrameSlot slot) noexcept
    {
        if (slot.slot < state->descriptors.size()) {
            const auto &partition         = state->descriptors[slot.slot];
            state->checkpoints[slot.slot] = {partition.resources, partition.samplers, partition.sets, partition.allocated.size(),
                                             state->samplerCaches[slot.slot].order.size()};
        }
    }

    std::optional<FrameError> VulkanRenderBackend::RollbackCompileTransaction(BackendFrameSlot slot) noexcept
    {
        if (slot.slot >= state->descriptors.size())
            return std::nullopt;
        auto       &partition  = state->descriptors[slot.slot];
        const auto &checkpoint = state->checkpoints[slot.slot];
        if (partition.allocated.size() > checkpoint.allocated) {
            const auto status = device.GetDeviceFn().vkFreeDescriptorSets(
                device.GetNativeHandle(), partition.pool, static_cast<uint32_t>(partition.allocated.size() - checkpoint.allocated),
                partition.allocated.data() + checkpoint.allocated);
            if (status != VK_SUCCESS) {
                auto error = VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
                ObserveFailure(error);
                return error;
            }
        }
        partition.allocated.resize(checkpoint.allocated);
        partition.resources = checkpoint.resources;
        partition.samplers  = checkpoint.samplers;
        partition.sets      = checkpoint.sets;
        auto &slotCache     = state->samplerCaches[slot.slot];
        while (slotCache.order.size() > checkpoint.seenSamplerTables) {
            slotCache.tables.erase(slotCache.order.back());
            slotCache.order.pop_back();
        }
        return std::nullopt;
    }

    BackendCompileResult VulkanRenderBackend::CompileGraph(BackendFrameSlot                        slot,
                                                           std::shared_ptr<const FrozenFrameGraph> graph,
                                                           const ResolvedFrameGraphHandles        &resolved)
    {
        auto result = compiler->Compile(std::move(graph), *this, slot, resolved);
        if (auto *error = std::get_if<FrameError>(&result))
            return std::move(*error);
        if (std::holds_alternative<FrameNoWork>(result))
            return FrameNoWork{};
        auto  plan = std::move(std::get<std::unique_ptr<VulkanCompiledFrame>>(result));
        auto *raw  = plan.get();
        return BackendCompilePlan{std::move(plan), raw->graph.get(), &raw->resources, raw->finalImageContents, &raw->reservation};
    }

    FrameRecordResult VulkanRenderBackend::RecordPrimary(EncodingSession &session, uint32_t encodeWorkers)
    {
        auto &plan       = *session.plan;
        auto &profile    = session.profile;
        auto  allocation = AllocatePlanCommand(plan.reservation, 0);
        if (auto *error = std::get_if<FrameError>(&allocation))
            return std::move(*error);
        auto                    *rhi    = std::get<CommandBuffer *>(allocation);
        const auto               native = static_cast<VulkanCommandBuffer *>(rhi)->GetNativeHandle();
        const auto              &fn     = device.GetDeviceFn();
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags      = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        const auto begun = fn.vkBeginCommandBuffer(native, &begin);
        if (begun != VK_SUCCESS)
            return VulkanFrameError(begun, FrameErrorCode::ENCODE_FAILED);
        if (state->bindingBackend)
            state->bindingBackend->BeginCommandBuffer(fn, native, state->unifiedHeapBind);
        if (profile) {
            fn.vkCmdResetQueryPool(native, profile->pool, 0, profile->queryCount);
            fn.vkCmdWriteTimestamp(native, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profile->pool, 0);
        }
        plan.encoder->Encode(fn, native, *rhi, session.fragments, &state->unifiedHeapBind);
        if (profile)
            fn.vkCmdWriteTimestamp(native, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, profile->pool, 1);
        const auto ended = fn.vkEndCommandBuffer(native);
        if (ended == VK_ERROR_DEVICE_LOST)
            return VulkanFrameError(ended, FrameErrorCode::ENCODE_FAILED);
        if (plan.encoder->encodeError)
            return std::move(*plan.encoder->encodeError);
        if (ended != VK_SUCCESS)
            return VulkanFrameError(ended, FrameErrorCode::ENCODE_FAILED);

        FrameRecordingInputs inputs;
        inputs.profile = std::move(profile);
        {
            const auto  poolStats = device.GetTransientPool().GetStats();
            const auto  gfxPso    = device.GetFramePipelineCache().GetStats();
            const auto  cmpPso    = device.GetFrameComputePipelineCache().GetStats();
            const auto  rpStats   = device.GetRenderPassCache().GetStats();
            const auto  fbStats   = device.GetFramebufferCache().GetStats();
            const auto &descSlot  = state->descriptors[plan.reservation.identity.slot.slot];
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
            inputs.telemetry.resourceDescriptorsUsed = descSlot.resources;
            inputs.telemetry.samplerDescriptorsUsed  = descSlot.samplers;
            inputs.telemetry.descriptorSetsUsed      = descSlot.sets;
            inputs.telemetry.mergedRenderPasses      = plan.mergedRenderPasses;
            inputs.telemetry.mergedSubpasses         = plan.mergedSubpasses;
            inputs.telemetry.memorylessImages        = plan.memorylessImages;
            inputs.telemetry.memorylessSavedBytes    = plan.memorylessSavedBytes;
            inputs.telemetry.elidedStoreOps          = plan.elidedStoreOps;
        }
        inputs.payload = std::make_shared<FrameGpuPayload<VulkanFrameEncoder>>(
            FrameGpuPayload<VulkanFrameEncoder>{std::move(plan.resources), std::move(plan.encoder)});
        inputs.receipt = {std::move(plan.graph), std::move(plan.livePasses)};
        return FinishPlanRecording(plan.reservation, std::move(inputs));
    }

    FrameDispatchResult VulkanRenderBackend::DispatchBackendEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
    {
        if (!MatchesIssuedPlan(compiled))
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Compiled frame does not match active slot"};
        auto *plan    = static_cast<VulkanCompiledFrame *>(compiled.get());
        auto  started = BeginEncoding(plan->reservation);
        if (std::holds_alternative<FrameError>(started))
            return started;
        auto batch    = std::make_unique<EncodingSession>();
        batch->ticket = std::get<EncodingTicket>(started);
        batch->plan.reset(static_cast<VulkanCompiledFrame *>(compiled.release()));
        const uint32_t slotIdx = batch->ticket.frame.slot.slot;
        ClearIssuedPlan(slotIdx);
        const auto ticket = batch->ticket;

        if (state->gpuProfiling) {
            batch->profile = std::make_shared<VulkanProfile>(device);
            if (auto error = batch->profile->Init(state->querySlots[slotIdx], state->timestampMask, state->timestampPeriod, *plan)) {
                PublishEncoding(ticket, *error);
                return ticket;
            }
            plan->encoder->profilePool       = batch->profile->pool;
            plan->encoder->profileQuerySlots = batch->profile->querySlots;
        }

        const bool useParallel = framePool != nullptr && framePool->GetThreadCount() > 1 && plan->encodeTasks.size() > 1 &&
                                 device.GetDeviceFn().vkCmdExecuteCommands != nullptr;
        if (!useParallel) {
            batch->encodeWorkers = 1;
            PublishEncoding(ticket, RecordPrimary(*batch, 1));
            return ticket;
        }

        const uint32_t poolThreads = framePool->GetThreadCount();
        const uint32_t workerJobs  = std::min<uint32_t>(static_cast<uint32_t>(plan->encodeTasks.size()), poolThreads);
        auto          &slotParts   = state->partitions[slotIdx];
        while (slotParts.size() < poolThreads) {
            WorkerPartition<VulkanCommandPool, VkCommandBuffer> part;
            part.pool = std::make_unique<VulkanCommandPool>(device, device.GetQueueFamilyIndex(QueueType::GRAPHICS),
                                                            VK_COMMAND_BUFFER_LEVEL_SECONDARY, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
            if (!part.pool->Init()) {
                PublishEncoding(ticket, FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize Vulkan worker secondary command pool"});
                return ticket;
            }
            slotParts.push_back(std::move(part));
        }

        batch->encodeWorkers = workerJobs;
        state->workerAffinity.Prepare(framePool, poolThreads);
        if (auto error = DispatchParallelBatch(*framePool, GetMaxRecordingsPerSlot(), batch, plan->encodeTasks.size(),
                                               [this]() { NotifyWakeup(); },
                                               "Vulkan encode task/recording budget exceeded", "Vulkan dispatcher rejected the batch",
                                               [this](EncodingSession &session, uint32_t task, uint32_t worker) {
                                                   return state->Encode(device, session, task, worker);
                                               },
                                               &state->workerAffinity)) {
            PublishEncoding(ticket, std::move(*error));
            return ticket;
        }
        state->sessions[slotIdx] = std::move(batch);
        return ticket;
    }

    FrameCollectResult VulkanRenderBackend::PollBackendEncode(const EncodingTicket &ticket) noexcept
    {
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->sessions.size()) {
            if (PollParallelBatch(
                    state->sessions[slotIdx], ticket,
                    [this](EncodingSession &session) { return RecordPrimary(session, session.encodeWorkers); },
                    [this](const EncodingTicket &t, FrameRecordResult r) { PublishEncoding(t, std::move(r)); },
                    [this](const EncodingTicket &t) { PublishCancelledEncoding(t); }))
                return FramePending{};
        }
        return TryCollectPublishedEncode(ticket);
    }

    FrameOperationResult VulkanRenderBackend::CancelBackendEncode(const EncodingTicket &ticket) noexcept
    {
        if (auto valid = ValidateCancelTicket(ticket); std::holds_alternative<FrameError>(valid))
            return valid;
        const uint32_t slotIdx = ticket.frame.slot.slot;
        if (slotIdx < state->sessions.size() && state->sessions[slotIdx] && state->sessions[slotIdx]->ticket == ticket) {
            state->sessions[slotIdx]->cancelled.store(true, std::memory_order_release);
            return FrameOperationComplete{};
        }
        return CancelPublishedEncode(ticket);
    }

    FrameOperationResult VulkanRenderBackend::SubmitNativeUploadBatch(const ResolvedUploadBatch &batch, uint64_t uploadSerial) noexcept
    {
        const bool anyPreserve = std::any_of(batch.images.begin(), batch.images.end(), [](const auto &img) { return img.preserveContents; });
        Queue     *transferQueue = device.GetQueue(QueueType::TRANSFER);
        Queue     *graphicsQueue = device.GetQueue(QueueType::GRAPHICS);
        // Preserving SHADER_READ_ONLY contents requires graphics-queue execution to avoid transfer-queue layout restrictions.
        const bool     useTransfer   = (!anyPreserve && batch.queue == QueueClass::TRANSFER && transferQueue != nullptr);
        Queue         *targetQueue   = useTransfer ? transferQueue : graphicsQueue;
        const uint32_t targetFamily  = device.GetQueueFamilyIndex(useTransfer ? QueueType::TRANSFER : QueueType::GRAPHICS);
        const uint32_t gfxFamily     = device.GetQueueFamilyIndex(QueueType::GRAPHICS);
        const bool     crossFamily   = (targetFamily != gfxFamily);
        if (!targetQueue)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan upload queue unavailable"};

        uint64_t totalStagingBytes = 0;
        for (const auto &b : batch.buffers) {
            const uint64_t aligned = AlignUpU64(totalStagingBytes, 16u);
            if (aligned == UINT64_MAX || b.data.size() > UINT64_MAX - aligned)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan upload staging size overflow"};
            totalStagingBytes = aligned + b.data.size();
        }
        for (const auto &img : batch.images) {
            const auto &fmt = GetImageFormatInfo(img.desc.format);
            if (!fmt.blockSize || !img.imageExtent.width || !img.imageExtent.height || !img.imageExtent.depth)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid Vulkan image upload format or extent"};
            const uint32_t bw         = std::max(1u, fmt.blockWidth);
            const uint32_t bh         = std::max(1u, fmt.blockHeight);
            const uint64_t tightRow   = ((uint64_t(img.imageExtent.width) + bw - 1u) / bw) * fmt.blockSize;
            const uint64_t rows       = (uint64_t(img.imageExtent.height) + bh - 1u) / bh;
            const uint64_t totalRows  = rows * img.imageExtent.depth;
            if (tightRow > 0u && totalRows > UINT64_MAX / tightRow)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan upload staging size overflow"};
            const uint64_t tightBytes = tightRow * totalRows;
            const uint64_t srcPitch   = img.rowPitch ? uint64_t(img.rowPitch) : tightRow;
            if (totalRows > 1u && srcPitch > (UINT64_MAX - tightRow) / (totalRows - 1u))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vulkan image upload strided size overflows"};
            const uint64_t needed = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
            if ((img.rowPitch != 0u && img.rowPitch < tightRow) || img.data.size() < tightBytes || img.data.size() < needed)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vulkan image upload payload is smaller than required image extent"};
            const uint64_t aligned = AlignUpU64(totalStagingBytes, 16u);
            if (aligned == UINT64_MAX || tightBytes > UINT64_MAX - aligned)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Vulkan upload staging size overflow"};
            totalStagingBytes = aligned + tightBytes;
        }
        if (totalStagingBytes == 0u) {
            if (!batch.images.empty())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vulkan image upload requires nonzero staging size"};
            OnUploadSerialCompleted(uploadSerial);
            return FrameOperationComplete{};
        }

        Buffer::Descriptor stDesc{};
        stDesc.size   = totalStagingBytes;
        stDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
        stDesc.memory = MemoryType::CPU_TO_GPU;
        BufferPtr staging(device.CreateBuffer(stDesc));
        if (!staging)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to create Vulkan async upload staging buffer"};

        uint8_t *mapped = staging->Map();
        if (!mapped)
            return FrameError{FrameErrorCode::INVALID_STATE, "Failed to map Vulkan async upload staging buffer"};

        std::vector<uint64_t> bufOffsets(batch.buffers.size(), 0);
        std::vector<uint64_t> imgOffsets(batch.images.size(), 0);
        uint64_t              cursor = 0;
        for (size_t i = 0; i < batch.buffers.size(); ++i) {
            cursor        = AlignUpU64(cursor, 16u);
            bufOffsets[i] = cursor;
            if (!batch.buffers[i].data.empty())
                std::memcpy(mapped + cursor, batch.buffers[i].data.data(), batch.buffers[i].data.size());
            cursor += batch.buffers[i].data.size();
        }
        for (size_t i = 0; i < batch.images.size(); ++i) {
            const auto    &img      = batch.images[i];
            const auto    &fmt      = GetImageFormatInfo(img.desc.format);
            const uint32_t bw       = std::max(1u, fmt.blockWidth);
            const uint32_t bh       = std::max(1u, fmt.blockHeight);
            const uint64_t tightRow = ((img.imageExtent.width + bw - 1) / bw) * fmt.blockSize;
            const uint64_t rows     = (img.imageExtent.height + bh - 1) / bh;
            const uint64_t srcPitch = img.rowPitch ? img.rowPitch : tightRow;
            cursor                  = AlignUpU64(cursor, 16u);
            imgOffsets[i]           = cursor;
            for (uint32_t z = 0; z < img.imageExtent.depth; ++z) {
                for (uint64_t r = 0; r < rows; ++r) {
                    const uint64_t srcOff = (z * rows + r) * srcPitch;
                    const uint64_t dstOff = cursor + (z * rows + r) * tightRow;
                    if (srcOff < img.data.size()) {
                        const uint64_t copyLen = std::min<uint64_t>(tightRow, img.data.size() - srcOff);
                        std::memcpy(mapped + dstOff, img.data.data() + srcOff, static_cast<size_t>(copyLen));
                    }
                }
            }
            cursor += tightRow * rows * img.imageExtent.depth;
        }
        if (staging)
            staging->UnMap();

        auto cmdPool = std::make_unique<VulkanCommandPool>(device, targetFamily, VK_COMMAND_BUFFER_LEVEL_PRIMARY, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
        if (!cmdPool->Init())
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to create Vulkan async upload command pool"};
        CommandBuffer *rhiCmd = cmdPool->Allocate();
        if (!rhiCmd)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate Vulkan async upload command buffer"};
        VkCommandBuffer cmd = static_cast<VulkanCommandBuffer *>(rhiCmd)->GetNativeHandle();
        const auto     &fn  = device.GetDeviceFn();

        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (const VkResult r = fn.vkBeginCommandBuffer(cmd, &begin); r != VK_SUCCESS)
            return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);

        std::vector<PendingBufferAcquire> preBufAcquires;
        std::vector<PendingImageAcquire>  preImgAcquires;
        if (!crossFamily) {
            std::lock_guard uploadLock(state->uploadMutex);
            preBufAcquires.swap(state->pendingBufferAcquires);
            preImgAcquires.swap(state->pendingImageAcquires);
            if (!preBufAcquires.empty() || !preImgAcquires.empty()) {
                const uint32_t                      transferFamily = device.GetQueueFamilyIndex(QueueType::TRANSFER);
                std::vector<VkBufferMemoryBarrier2> acqBufBarriers;
                std::vector<VkImageMemoryBarrier2>  acqImgBarriers;
                acqBufBarriers.reserve(preBufAcquires.size());
                acqImgBarriers.reserve(preImgAcquires.size());
                for (const auto &ba : preBufAcquires) {
                    VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                    bb.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
                    bb.srcAccessMask       = VK_ACCESS_2_NONE;
                    bb.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    bb.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                    bb.srcQueueFamilyIndex = transferFamily;
                    bb.dstQueueFamilyIndex = gfxFamily;
                    bb.buffer              = static_cast<VulkanBuffer *>(ba.buffer.Get())->GetNativeHandle();
                    bb.offset              = ba.offset;
                    bb.size                = ba.size;
                    acqBufBarriers.push_back(bb);
                }
                for (const auto &ia : preImgAcquires) {
                    VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                    ib.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
                    ib.srcAccessMask       = VK_ACCESS_2_NONE;
                    ib.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    ib.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                    ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    ib.newLayout           = ia.newLayout;
                    ib.srcQueueFamilyIndex = transferFamily;
                    ib.dstQueueFamilyIndex = gfxFamily;
                    ib.image               = static_cast<VulkanImage *>(ia.image.Get())->GetNativeHandle();
                    ib.subresourceRange    = {ia.aspect, ia.mipLevel, 1, ia.arrayLayer, 1};
                    acqImgBarriers.push_back(ib);
                }
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                dep.bufferMemoryBarrierCount = static_cast<uint32_t>(acqBufBarriers.size());
                dep.pBufferMemoryBarriers    = acqBufBarriers.data();
                dep.imageMemoryBarrierCount  = static_cast<uint32_t>(acqImgBarriers.size());
                dep.pImageMemoryBarriers     = acqImgBarriers.data();
                fn.vkCmdPipelineBarrier2(cmd, &dep);
            }
        }

        if (!batch.images.empty()) {
            std::vector<VkImageMemoryBarrier2> preBarriers;
            preBarriers.reserve(batch.images.size());
            for (const auto &img : batch.images) {
                const VkImageAspectFlags aspect = GetImageFormatInfo(img.desc.format).hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                VkImageMemoryBarrier2    b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.srcStageMask        = img.preserveContents ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_NONE;
                b.srcAccessMask       = img.preserveContents ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : VK_ACCESS_2_NONE;
                b.dstStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                b.dstAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                b.oldLayout           = img.preserveContents ? TargetUploadedImageLayout(img.desc) : VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image               = static_cast<VulkanImage *>(img.image.Get())->GetNativeHandle();
                b.subresourceRange    = {aspect, img.mipLevel, 1, img.arrayLayer, 1};
                preBarriers.push_back(b);
            }
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = static_cast<uint32_t>(preBarriers.size());
            dep.pImageMemoryBarriers    = preBarriers.data();
            fn.vkCmdPipelineBarrier2(cmd, &dep);
        }

        const VkBuffer vkStaging = staging ? static_cast<VulkanBuffer *>(staging.Get())->GetNativeHandle() : VK_NULL_HANDLE;
        for (size_t i = 0; i < batch.buffers.size(); ++i) {
            if (batch.buffers[i].data.empty())
                continue;
            VkBufferCopy region{bufOffsets[i], batch.buffers[i].dstOffset, batch.buffers[i].data.size()};
            fn.vkCmdCopyBuffer(cmd, vkStaging, static_cast<VulkanBuffer *>(batch.buffers[i].buffer.Get())->GetNativeHandle(), 1, &region);
        }
        for (size_t i = 0; i < batch.images.size(); ++i) {
            const auto              &img    = batch.images[i];
            const VkImageAspectFlags aspect = GetImageFormatInfo(img.desc.format).hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            VkBufferImageCopy        region{};
            region.bufferOffset      = imgOffsets[i];
            region.bufferRowLength   = 0;
            region.bufferImageHeight = 0;
            region.imageSubresource  = {aspect, img.mipLevel, img.arrayLayer, 1};
            region.imageOffset       = {img.imageOffset.x, img.imageOffset.y, img.imageOffset.z};
            region.imageExtent       = {img.imageExtent.width, img.imageExtent.height, img.imageExtent.depth};
            fn.vkCmdCopyBufferToImage(cmd, vkStaging, static_cast<VulkanImage *>(img.image.Get())->GetNativeHandle(),
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        }

        std::vector<VkBufferMemoryBarrier2> postBufBarriers;
        std::vector<VkImageMemoryBarrier2>  postImgBarriers;
        std::vector<PendingBufferAcquire>   newBufAcquires;
        std::vector<PendingImageAcquire>    newImgAcquires;
        for (const auto &b : batch.buffers) {
            if (b.data.empty())
                continue;
            VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            bb.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
            bb.srcAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bb.dstStageMask        = crossFamily ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            bb.dstAccessMask       = crossFamily ? VK_ACCESS_2_NONE : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            bb.srcQueueFamilyIndex = crossFamily ? targetFamily : VK_QUEUE_FAMILY_IGNORED;
            bb.dstQueueFamilyIndex = crossFamily ? gfxFamily : VK_QUEUE_FAMILY_IGNORED;
            bb.buffer              = static_cast<VulkanBuffer *>(b.buffer.Get())->GetNativeHandle();
            bb.offset              = b.dstOffset;
            bb.size                = b.data.size();
            postBufBarriers.push_back(bb);
            if (crossFamily)
                newBufAcquires.push_back({b.buffer, b.dstOffset, b.data.size()});
        }
        for (const auto &img : batch.images) {
            const VkImageAspectFlags aspect    = GetImageFormatInfo(img.desc.format).hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const VkImageLayout      newLayout = TargetUploadedImageLayout(img.desc);
            VkImageMemoryBarrier2    ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
            ib.srcAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            ib.dstStageMask        = crossFamily ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ib.dstAccessMask       = crossFamily ? VK_ACCESS_2_NONE : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.newLayout           = newLayout;
            ib.srcQueueFamilyIndex = crossFamily ? targetFamily : VK_QUEUE_FAMILY_IGNORED;
            ib.dstQueueFamilyIndex = crossFamily ? gfxFamily : VK_QUEUE_FAMILY_IGNORED;
            ib.image               = static_cast<VulkanImage *>(img.image.Get())->GetNativeHandle();
            ib.subresourceRange    = {aspect, img.mipLevel, 1, img.arrayLayer, 1};
            postImgBarriers.push_back(ib);
            if (crossFamily)
                newImgAcquires.push_back({img.image, newLayout, img.mipLevel, img.arrayLayer, aspect});
        }
        if (!postBufBarriers.empty() || !postImgBarriers.empty()) {
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.bufferMemoryBarrierCount = static_cast<uint32_t>(postBufBarriers.size());
            dep.pBufferMemoryBarriers    = postBufBarriers.data();
            dep.imageMemoryBarrierCount  = static_cast<uint32_t>(postImgBarriers.size());
            dep.pImageMemoryBarriers     = postImgBarriers.data();
            fn.vkCmdPipelineBarrier2(cmd, &dep);
        }

        if (const VkResult r = fn.vkEndCommandBuffer(cmd); r != VK_SUCCESS) {
            if (!preBufAcquires.empty() || !preImgAcquires.empty()) {
                std::lock_guard uploadLock(state->uploadMutex);
                state->RestorePendingAcquiresLocked(preBufAcquires, preImgAcquires);
            }
            return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);
        }

        std::lock_guard uploadLock(state->uploadMutex);
        const uint64_t  prevTimeline = state->uploadTimelineSubmitted.load(std::memory_order_acquire);
        const uint64_t  timelineVal  = prevTimeline + 1;

        SubmitInfo submit{};
        submit.commandBuffers   = {rhiCmd};
        const bool switchedQueue = prevTimeline > 0 && state->lastUploadQueueFamily != UINT32_MAX && state->lastUploadQueueFamily != targetFamily;
        if ((switchedQueue || !preBufAcquires.empty() || !preImgAcquires.empty()) &&
            prevTimeline > state->lastObservedUploadTimeline.load(std::memory_order_acquire)) {
            submit.waitSemaphores.push_back({state->uploadTimeline.Get(), prevTimeline, PipelineStageBit::TOP});
        }
        submit.signalSemaphores = {{state->uploadTimeline.Get(), timelineVal, useTransfer ? PipelineStageBit::TRANSFER : PipelineStageBit::BOTTOM}};
        const auto res          = targetQueue->TrySubmit(submit);
        if (res.status != QueueSubmitStatus::ACCEPTED) {
            state->RestorePendingAcquiresLocked(preBufAcquires, preImgAcquires);
            return FrameError{res.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                              "Vulkan async upload submission failed", res.error};
        }

        state->lastUploadQueueFamily = targetFamily;
        state->uploadTimelineSubmitted.store(timelineVal, std::memory_order_release);
        InFlightUpload inFlight{};
        inFlight.timelineValue = timelineVal;
        inFlight.uploadSerial  = uploadSerial;
        inFlight.staging       = std::move(staging);
        inFlight.pool          = std::move(cmdPool);
        for (const auto &b : batch.buffers)
            inFlight.dstBuffers.push_back(b.buffer);
        for (const auto &img : batch.images)
            inFlight.dstImages.push_back(img.image);
        for (auto &a : preBufAcquires)
            inFlight.dstBuffers.push_back(std::move(a.buffer));
        for (auto &a : preImgAcquires)
            inFlight.dstImages.push_back(std::move(a.image));
        state->inFlightUploads.push_back(std::move(inFlight));
        for (auto &a : newBufAcquires)
            state->AddOrReplaceBufferAcquireLocked(std::move(a));
        for (auto &a : newImgAcquires)
            state->AddOrReplaceImageAcquireLocked(std::move(a));
        return FrameOperationComplete{};
    }

    void VulkanRenderBackend::OnBeforeQueueSubmit(SubmitInfo                         &submission,
                                                  std::span<const SurfacePresentItem> /*presents*/,
                                                  std::span<SwapChain *const>         /*presentSwapChains*/,
                                                  std::span<const uint64_t>           /*presentSerials*/,
                                                  std::vector<CounterPtr<RefObject>> &extraPins,
                                                  std::vector<uint8_t>               &/*handledPresents*/) noexcept
    {
        // Synchronize graphics submission against any pending async TRANSFER queue uploads.
        std::vector<PendingBufferAcquire> bufAcquires;
        std::vector<PendingImageAcquire>  imgAcquires;
        uint64_t                          waitUploadVal = 0;
        {
            std::lock_guard lock(state->uploadMutex);
            const uint64_t  submitted = state->uploadTimelineSubmitted.load(std::memory_order_acquire);
            if (submitted > state->lastObservedUploadTimeline.load(std::memory_order_acquire))
                waitUploadVal = submitted;
            bufAcquires.swap(state->pendingBufferAcquires);
            imgAcquires.swap(state->pendingImageAcquires);
        }
        if (waitUploadVal > 0 && state->uploadTimeline) {
            submission.waitSemaphores.push_back({state->uploadTimeline.Get(), waitUploadVal, PipelineStageBit::TOP});
            extraPins.emplace_back(state->uploadTimeline.Get());
        }
        if (!bufAcquires.empty() || !imgAcquires.empty()) {
            const uint32_t transferFamily = device.GetQueueFamilyIndex(QueueType::TRANSFER);
            const uint32_t gfxFamily      = device.GetQueueFamilyIndex(QueueType::GRAPHICS);
            auto           pin            = CounterPtr<AcquireCommandPin>(new AcquireCommandPin());
            pin->pool = std::make_unique<VulkanCommandPool>(device, gfxFamily, VK_COMMAND_BUFFER_LEVEL_PRIMARY, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
            bool recordedAcquire = false;
            if (pin->pool->Init()) {
                if (CommandBuffer *acqRhi = pin->pool->Allocate()) {
                    VkCommandBuffer          acqCmd = static_cast<VulkanCommandBuffer *>(acqRhi)->GetNativeHandle();
                    const auto              &fn     = device.GetDeviceFn();
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    if (fn.vkBeginCommandBuffer(acqCmd, &begin) == VK_SUCCESS) {
                        std::vector<VkBufferMemoryBarrier2> bbs;
                        std::vector<VkImageMemoryBarrier2>  ibs;
                        bbs.reserve(bufAcquires.size());
                        ibs.reserve(imgAcquires.size());
                        for (const auto &ba : bufAcquires) {
                            VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                            bb.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
                            bb.srcAccessMask       = VK_ACCESS_2_NONE;
                            bb.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                            bb.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                            bb.srcQueueFamilyIndex = transferFamily;
                            bb.dstQueueFamilyIndex = gfxFamily;
                            bb.buffer              = static_cast<VulkanBuffer *>(ba.buffer.Get())->GetNativeHandle();
                            bb.offset              = ba.offset;
                            bb.size                = ba.size;
                            bbs.push_back(bb);
                            pin->buffers.push_back(ba.buffer);
                        }
                        for (const auto &ia : imgAcquires) {
                            VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                            ib.srcStageMask        = VK_PIPELINE_STAGE_2_NONE;
                            ib.srcAccessMask       = VK_ACCESS_2_NONE;
                            ib.dstStageMask        = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                            ib.dstAccessMask       = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                            ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            ib.newLayout           = ia.newLayout;
                            ib.srcQueueFamilyIndex = transferFamily;
                            ib.dstQueueFamilyIndex = gfxFamily;
                            ib.image               = static_cast<VulkanImage *>(ia.image.Get())->GetNativeHandle();
                            ib.subresourceRange    = {ia.aspect, ia.mipLevel, 1, ia.arrayLayer, 1};
                            ibs.push_back(ib);
                            pin->images.push_back(ia.image);
                        }
                        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                        dep.bufferMemoryBarrierCount = static_cast<uint32_t>(bbs.size());
                        dep.pBufferMemoryBarriers    = bbs.data();
                        dep.imageMemoryBarrierCount  = static_cast<uint32_t>(ibs.size());
                        dep.pImageMemoryBarriers     = ibs.data();
                        fn.vkCmdPipelineBarrier2(acqCmd, &dep);
                        if (fn.vkEndCommandBuffer(acqCmd) == VK_SUCCESS) {
                            submission.commandBuffers.insert(submission.commandBuffers.begin(), acqRhi);
                            extraPins.emplace_back(pin.Get());
                            state->stagedBufAcquires = std::move(bufAcquires);
                            state->stagedImgAcquires = std::move(imgAcquires);
                            recordedAcquire          = true;
                        }
                    }
                }
            }
            if (!recordedAcquire) {
                std::lock_guard lock(state->uploadMutex);
                state->RestorePendingAcquiresLocked(bufAcquires, imgAcquires);
            }
        }

        // Signal graphics timeline semaphore so OS-native completion wakeup fires on GPU completion.
        if (state->graphicsTimeline) {
            const uint64_t nextGfxVal = state->graphicsTimelineSubmitted.fetch_add(1, std::memory_order_acq_rel) + 1;
            submission.signalSemaphores.push_back({state->graphicsTimeline.Get(), nextGfxVal, PipelineStageBit::BOTTOM});
            extraPins.emplace_back(state->graphicsTimeline.Get());
        }
    }

    void VulkanRenderBackend::OnQueueSubmitOutcome(bool submitted) noexcept
    {
        std::vector<PendingBufferAcquire> stagedBufs;
        std::vector<PendingImageAcquire>  stagedImgs;
        stagedBufs.swap(state->stagedBufAcquires);
        stagedImgs.swap(state->stagedImgAcquires);
        if (!submitted && (!stagedBufs.empty() || !stagedImgs.empty())) {
            std::lock_guard lock(state->uploadMutex);
            state->RestorePendingAcquiresLocked(stagedBufs, stagedImgs);
        }
    }

    void VulkanRenderBackend::OnWaitIdle() noexcept
    {
        if (Queue *transfer = device.GetQueue(QueueType::TRANSFER))
            transfer->WaitIdle();
        if (Queue *graphics = device.GetQueue(QueueType::GRAPHICS))
            graphics->WaitIdle();
        const uint64_t submitted = state->uploadTimelineSubmitted.load(std::memory_order_acquire);
        state->lastObservedUploadTimeline.store(submitted, std::memory_order_release);
        const uint64_t maxSerial = state->RetireCompletedUploads(submitted);
        uint64_t       knownMax  = maxSerial;
        {
            std::lock_guard lock(state->uploadMutex);
            knownMax = std::max(knownMax, state->maxRetiredUploadSerial);
        }
        if (knownMax > 0)
            OnUploadSerialCompleted(knownMax);
    }

} // namespace sky::aurora
