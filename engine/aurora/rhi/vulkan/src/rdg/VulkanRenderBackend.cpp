#include <rdg/VulkanRenderBackend.h>

#include "VulkanBindlessTable.h"
#include "VulkanFrameContext.h"
#include "VulkanGraphResources.h"
#include "VulkanSync.h"
#include <VulkanBuffer.h>
#include <VulkanCommandPool.h>
#include <VulkanConversion.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanInstance.h>
#include <VulkanQueue.h>
#include <VulkanSemaphore.h>
#include <common/BackendValidationUtils.h>
#include <common/BindingGroupCache.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace sky::aurora {
    namespace {
        VkImageLayout TargetUploadedImageLayout(const BackendImageDesc &desc) noexcept
        {
            if (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)) {
                return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            if (desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)) {
                return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }

        struct UploadCommandSlot {
            std::unique_ptr<VulkanCommandPool> pool;
            CommandBuffer                     *uploadCmd           = nullptr;
            CommandBuffer                     *qfotCmd             = nullptr;
            uint64_t                           inFlightUploadValue = 0;
        };

        struct InFlightUpload {
            uint64_t               uploadValue = 0;
            uint32_t               queueFamily = UINT32_MAX;
            bool                   isCopyQueue = false;
            std::vector<BufferPtr> pinnedBuffers;
            std::vector<ImagePtr>  pinnedImages;
        };

        void RecordQfotAcquires(const VulkanDevice                         &device,
                                VkCommandBuffer                             cmd,
                                uint32_t                                    transferFamily,
                                uint32_t                                    gfxFamily,
                                std::span<const VulkanPendingBufferAcquire> bufAcquires,
                                std::span<const VulkanPendingImageAcquire>  imgAcquires) noexcept
        {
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
            }
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.bufferMemoryBarrierCount = static_cast<uint32_t>(bbs.size());
            dep.pBufferMemoryBarriers    = bbs.data();
            dep.imageMemoryBarrierCount  = static_cast<uint32_t>(ibs.size());
            dep.pImageMemoryBarriers     = ibs.data();
            VulkanSync::CmdPipelineBarrier(device, cmd, dep);
        }
    } // namespace

    struct VulkanRenderBackend::State {
        RenderBackendInit initInfo;
        uint64_t          timestampMask   = 0;
        double            timestampPeriod = 0;

        // Region 2 persistent BindingGroupCache (VkDescriptorPool with FREE_DESCRIPTOR_SET_BIT).
        std::mutex                         r2DescPoolMutex;
        VkDescriptorPool                   r2DescPool          = VK_NULL_HANDLE;
        uint32_t                           r2DescAllocatedSets = 0u;
        BindingGroupCache<VkDescriptorSet> r2DescSetCache{8192u};

        // Generational handles for per-context internal upload ring pages excluded from Region 2 caching.
        mutable std::shared_mutex                                            internalUploadPagesMutex;
        std::unordered_set<BufferHandle, BackendHandleHash<BufferHandleTag>> internalUploadPages;
        std::atomic_uint32_t                                                 internalUploadPageCount{0u};

        // Device upload pools (reused under uploadSubmitMutex) and native timeline completion waiter.
        std::vector<UploadCommandSlot> copyUploadSlots;
        std::vector<UploadCommandSlot> graphicsUploadSlots;
        uint32_t                       lastUploadFamily         = UINT32_MAX;
        uint64_t                       lastSubmittedUploadValue = 0;

        SemaphorePtr               uploadTimelineSema;
        SemaphorePtr               stopTimelineSema;
        PFN_vkSignalSemaphore      pfnSignalSemaphore = nullptr;
        std::mutex                 uploadStateMutex;
        std::deque<InFlightUpload> inFlightUploads;
        std::atomic_bool           stoppingWaiter{false};
        std::thread                uploadWaiterThread;

        // Acyclic lock DAG leaf mutex: uploadSubmitMutex -> (copyQueueMutex | graphicsQueueMutex) -> qfotListMutex.
        std::mutex                              qfotListMutex;
        std::vector<VulkanPendingBufferAcquire> pendingBufferAcquires;
        std::vector<VulkanPendingImageAcquire>  pendingImageAcquires;
        uint64_t                                lastCopyUploadTimelineValue = 0;

        void AddOrReplaceBufferAcquireLocked(VulkanPendingBufferAcquire item)
        {
            for (auto &existing : pendingBufferAcquires) {
                if (existing.buffer.Get() == item.buffer.Get() && existing.offset == item.offset && existing.size == item.size) {
                    return;
                }
            }
            pendingBufferAcquires.push_back(std::move(item));
        }

        void AddOrReplaceImageAcquireLocked(VulkanPendingImageAcquire item)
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

        void RestorePendingAcquiresLocked(std::vector<VulkanPendingBufferAcquire> &bufs,
                                          std::vector<VulkanPendingImageAcquire>  &imgs)
        {
            for (auto &ba : bufs) {
                AddOrReplaceBufferAcquireLocked(std::move(ba));
            }
            for (auto &ia : imgs) {
                AddOrReplaceImageAcquireLocked(std::move(ia));
            }
            bufs.clear();
            imgs.clear();
        }

        UploadCommandSlot *AcquireUploadSlot(VulkanDevice                   &dev,
                                             std::vector<UploadCommandSlot> &poolVec,
                                             uint32_t                        queueFamily,
                                             bool                            needQfotCmd,
                                             uint64_t                        completedUploadVal) noexcept
        {
            for (auto &slot : poolVec) {
                if (slot.inFlightUploadValue <= completedUploadVal) {
                    if (dev.GetDeviceFn().vkResetCommandPool(dev.GetNativeHandle(), slot.pool->GetNativeHandle(), 0) != VK_SUCCESS) {
                        return nullptr;
                    }
                    slot.inFlightUploadValue = 0;
                    return &slot;
                }
            }
            UploadCommandSlot created;
            created.pool = std::make_unique<VulkanCommandPool>(
                dev, queueFamily, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
            if (!created.pool->Init()) {
                return nullptr;
            }
            created.uploadCmd = created.pool->Allocate();
            if (!created.uploadCmd) {
                return nullptr;
            }
            if (needQfotCmd) {
                created.qfotCmd = created.pool->Allocate();
                if (!created.qfotCmd) {
                    return nullptr;
                }
            }
            poolVec.push_back(std::move(created));
            return &poolVec.back();
        }
    };

    VulkanRenderBackend::VulkanRenderBackend(VulkanDevice &dev)
        : RhiRenderBackendBase(dev), device(dev), state(std::make_unique<State>())
    {
    }

    VulkanRenderBackend::~VulkanRenderBackend()
    {
        // Stop native upload timeline waiter thread before destroying GPU primitives.
        state->stoppingWaiter.store(true, std::memory_order_release);
        if (state->stopTimelineSema && state->pfnSignalSemaphore) {
            VkSemaphoreSignalInfo sig{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            sig.semaphore = static_cast<VulkanSemaphore *>(state->stopTimelineSema.Get())->GetNativeHandle();
            sig.value     = 1;
            state->pfnSignalSemaphore(device.GetNativeHandle(), &sig);
        }
        if (state->uploadWaiterThread.joinable()) {
            state->uploadWaiterThread.join();
        }

        OnWaitIdle();
        ShutdownBase();

        // Clear Region 2 cache before destroying the Region 2 descriptor pool.
        state->r2DescSetCache.Clear();
        if (state->r2DescPool != VK_NULL_HANDLE) {
            device.GetDeviceFn().vkDestroyDescriptorPool(device.GetNativeHandle(), state->r2DescPool, nullptr);
            state->r2DescPool = VK_NULL_HANDLE;
        }
        {
            std::lock_guard lock(state->qfotListMutex);
            state->pendingBufferAcquires.clear();
            state->pendingImageAcquires.clear();
        }
        {
            std::lock_guard lock(state->uploadStateMutex);
            state->inFlightUploads.clear();
        }
        state->copyUploadSlots.clear();
        state->graphicsUploadSlots.clear();
        state->uploadTimelineSema = {};
        state->stopTimelineSema   = {};
    }

    bool VulkanRenderBackend::InitBackend(const RenderBackendInit &init)
    {
        state->initInfo = init;

        // Populate AdapterInfo from Vulkan physical device properties and VRAM heaps.
        {
            const auto                &instFn = device.GetVulkanInstance().GetInstanceFn();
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
                if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    vram += memProps.memoryHeaps[i].size;
                }
            }
            adapter.dedicatedVideoMemory = vram;
        }

        // Populate Vulkan 1.2 capability fields on BackendCapabilities.
        {
            auto      &caps                  = MutableCapabilities();
            const bool depthResolveSupported = device.IsDepthStencilResolveEnabled() && !init.forceDisableDepthStencilResolve;
            caps.supportsDepthStencilResolve   = depthResolveSupported;
            caps.supportedDepthResolveModeMask = depthResolveSupported ? device.GetSupportedDepthResolveModeMask() : 0u;
            caps.supportsTransferQueue         = device.HasDedicatedTransferQueue() && device.GetQueue(QueueType::TRANSFER) != nullptr;
            caps.supportsTileLocalRead         = device.GetCapability().supportsTileLocalRead;
            caps.supportsDepthTileLocalRead    = device.GetCapability().supportsDepthTileLocalRead;
            caps.supportsResidencySet          = false;
            if (init.forceDisableBindless) {
                caps.bindless             = BindlessCapability::NONE;
                caps.maxBindlessResources = 0;
                caps.maxBindlessSamplers  = 0;
            }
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

        // Verify required Vulkan 1.2 functions for the active render and sync tier.
        const auto &fn = device.GetDeviceFn();
        if (device.IsDynamicRenderingEnabled()) {
            if (!fn.vkCmdBeginRendering || !fn.vkCmdEndRendering) {
                return false;
            }
        } else {
            if (!fn.vkCreateRenderPass2 || !fn.vkDestroyRenderPass || !fn.vkCreateFramebuffer || !fn.vkDestroyFramebuffer ||
                !fn.vkCmdBeginRenderPass2 || !fn.vkCmdNextSubpass2 || !fn.vkCmdEndRenderPass2) {
                return false;
            }
        }
        if (device.IsSynchronization2Enabled()) {
            if (!fn.vkCmdPipelineBarrier2 || !fn.vkQueueSubmit2) {
                return false;
            }
        } else {
            if (!fn.vkCmdPipelineBarrier || !fn.vkQueueSubmit) {
                return false;
            }
        }

        // Region 2 long-lived VkDescriptorPool with FREE_DESCRIPTOR_SET_BIT for LRU eviction.
        const uint32_t r2DescCap = init.persistentBindingGroupDescriptors;
        if (r2DescCap > 0u) {
            const uint32_t poolTypeCount =
                static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, std::max<uint64_t>(uint64_t(r2DescCap) * 4u, 64u)));
            std::array<VkDescriptorPoolSize, 7> sizes{{
                {VK_DESCRIPTOR_TYPE_SAMPLER, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, poolTypeCount},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, poolTypeCount},
            }};
            VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            poolInfo.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
            poolInfo.maxSets       = r2DescCap;
            poolInfo.poolSizeCount = static_cast<uint32_t>(sizes.size());
            poolInfo.pPoolSizes    = sizes.data();
            if (fn.vkCreateDescriptorPool(device.GetNativeHandle(), &poolInfo, nullptr, &state->r2DescPool) != VK_SUCCESS) {
                return false;
            }
            state->r2DescSetCache.SetMaxCapacity(r2DescCap);
            state->r2DescSetCache.SetDestroyCallback([this](VkDescriptorSet &set) {
                if (set != VK_NULL_HANDLE && state->r2DescPool != VK_NULL_HANDLE) {
                    std::lock_guard lock(state->r2DescPoolMutex);
                    device.GetDeviceFn().vkFreeDescriptorSets(device.GetNativeHandle(), state->r2DescPool, 1u, &set);
                    if (state->r2DescAllocatedSets > 0u) {
                        --state->r2DescAllocatedSets;
                    }
                    set = VK_NULL_HANDLE;
                }
            });
        } else {
            state->r2DescSetCache.SetMaxCapacity(0u);
        }

        // Start device upload completion waiter backed by Vulkan 1.2 native timeline semaphore.
        state->uploadTimelineSema = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0}));
        state->stopTimelineSema   = SemaphorePtr(device.CreateSema({SemaphoreType::TIMELINE, 0}));
        if (!state->uploadTimelineSema || !state->stopTimelineSema) {
            return false;
        }
        if (!fn.vkWaitSemaphores || !fn.vkGetSemaphoreCounterValue || !fn.vkSignalSemaphore) {
            return false;
        }
        const PFN_vkWaitSemaphores           pfnWait = fn.vkWaitSemaphores;
        const PFN_vkGetSemaphoreCounterValue pfnGet  = fn.vkGetSemaphoreCounterValue;
        state->pfnSignalSemaphore                    = fn.vkSignalSemaphore;
        state->uploadWaiterThread                    = std::thread([this, pfnWait, pfnGet]() {
            VkDevice    nativeDev = device.GetNativeHandle();
            VkSemaphore uplSema   = static_cast<VulkanSemaphore *>(state->uploadTimelineSema.Get())->GetNativeHandle();
            VkSemaphore stopSema  = static_cast<VulkanSemaphore *>(state->stopTimelineSema.Get())->GetNativeHandle();
            uint64_t    lastUpl   = 0;

            while (!state->stoppingWaiter.load(std::memory_order_acquire)) {
                VkSemaphore         semas[2]  = {uplSema, stopSema};
                uint64_t            values[2] = {lastUpl + 1u, 1u};
                VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                waitInfo.flags          = VK_SEMAPHORE_WAIT_ANY_BIT;
                waitInfo.semaphoreCount = 2;
                waitInfo.pSemaphores    = semas;
                waitInfo.pValues        = values;

                const VkResult res = pfnWait(nativeDev, &waitInfo, UINT64_MAX);
                if (state->stoppingWaiter.load(std::memory_order_acquire)) {
                    break;
                }
                if (res != VK_SUCCESS && res != VK_TIMEOUT) {
                    if (res == VK_ERROR_DEVICE_LOST) {
                        ObserveFailure(VulkanFrameError(res, FrameErrorCode::DEVICE_LOST));
                    }
                    std::vector<InFlightUpload> failed;
                    {
                        std::lock_guard lock(state->uploadStateMutex);
                        while (!state->inFlightUploads.empty()) {
                            failed.push_back(std::move(state->inFlightUploads.front()));
                            state->inFlightUploads.pop_front();
                        }
                    }
                    for (const auto &u : failed) {
                        NotifyUploadCompleted(u.uploadValue, true);
                    }
                    failed.clear();
                    break;
                }

                uint64_t curUpl = lastUpl;
                if (pfnGet(nativeDev, uplSema, &curUpl) == VK_SUCCESS && curUpl > lastUpl) {
                    lastUpl = curUpl;
                    std::vector<InFlightUpload> retired;
                    {
                        std::lock_guard lock(state->uploadStateMutex);
                        while (!state->inFlightUploads.empty() && state->inFlightUploads.front().uploadValue <= curUpl) {
                            retired.push_back(std::move(state->inFlightUploads.front()));
                            state->inFlightUploads.pop_front();
                        }
                    }
                    retired.clear();
                    NotifyUploadCompleted(curUpl, false);
                } else if (res == VK_SUCCESS) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });

        return true;
    }

    void VulkanRenderBackend::RegisterInternalUploadPageHandle(BufferHandle handle) noexcept
    {
        if (!handle.IsValid()) {
            return;
        }
        std::unique_lock lock(state->internalUploadPagesMutex);
        std::erase_if(state->internalUploadPages, [this](const BufferHandle &h) { return !GetBufferDesc(h).has_value(); });
        state->internalUploadPages.insert(handle);
        state->internalUploadPageCount.store(static_cast<uint32_t>(state->internalUploadPages.size()), std::memory_order_release);
    }

    bool VulkanRenderBackend::IsInternalUploadPage(BufferHandle handle) const noexcept
    {
        if (!handle.IsValid() || state->internalUploadPageCount.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        std::shared_lock lock(state->internalUploadPagesMutex);
        return state->internalUploadPages.contains(handle);
    }

    std::variant<FrameError, ImageHandle> VulkanRenderBackend::CreateImage(const BackendImageDesc &desc) noexcept
    {
        if (IsDeviceLostFlag()) {
            return FrameError{FrameErrorCode::DEVICE_LOST, "Device lost"};
        }
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !IsValidSampleCount(desc.samples) || !desc.extent.width || !desc.extent.height ||
            !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers || !desc.usage) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid image descriptor"};
        }
        const VkFormat vkFormat = FromPixelFormat(desc.format);
        if (vkFormat == VK_FORMAT_UNDEFINED) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Pixel format is unsupported on Vulkan"};
        }
        // Validate optimal-tiling format features before vkCreateImage to avoid Vulkan validation errors.
        VkFormatProperties props{};
        device.GetVulkanInstance().GetInstanceFn().vkGetPhysicalDeviceFormatProperties(device.GetGpuHandle(), vkFormat, &props);
        VkFormatFeatureFlags required = 0;
        if (desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)) {
            required |= VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        }
        if (desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)) {
            required |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        }
        if (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)) {
            required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        }
        if (desc.usage.TestBit(ImageUsageFlagBit::STORAGE)) {
            required |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        }
        if (desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET)) {
            required |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        }
        if (desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL)) {
            required |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
        }
        if ((props.optimalTilingFeatures & required) != required) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan physical device lacks required optimal-tiling format features"};
        }
        return RhiRenderBackendBase::CreateImage(desc);
    }

    FrameOperationResult VulkanRenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        if (!IsBindlessEnabled()) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless is disabled on this Vulkan backend"};
        }
        auto *bindless = device.GetBindlessTable();
        if (!bindless) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table unavailable"};
        }
        auto res = bindless->BeginRetire(handle);
        if (std::holds_alternative<FrameError>(res)) {
            return res;
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            bindless->FinishRetire(handle.kind, handle.index);
        } else {
            EnqueueRetire(std::move(retire), [bindless, kind = handle.kind, index = handle.index]() {
                bindless->FinishRetire(kind, index);
            });
        }
        return FrameOperationComplete{};
    }

    uint64_t VulkanRenderBackend::GetTimestampMask() const noexcept
    {
        return state->timestampMask;
    }

    double VulkanRenderBackend::GetTimestampPeriod() const noexcept
    {
        return state->timestampPeriod;
    }

    bool VulkanRenderBackend::IsBindlessEnabled() const noexcept
    {
        return !state->initInfo.forceDisableBindless && GetCapabilities().bindless != BindlessCapability::NONE;
    }

    uint32_t VulkanRenderBackend::GetPlannedParallelWorkers() const noexcept
    {
        return std::min<uint32_t>(std::max<uint32_t>(1u, GetCapabilities().maxThreads), 8u);
    }

    std::variant<FrameError, std::pair<VkDescriptorSet, bool>> VulkanRenderBackend::AcquirePersistentDescriptorSet(
        BindingGroupCacheKey                                             key,
        uint32_t                                                         descriptorWeight,
        SyncPoint                                                        usePoint,
        VkDescriptorSetLayout                                            layout,
        const std::function<std::optional<FrameError>(VkDescriptorSet)> &writeFn)
    {
        if (state->r2DescPool == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Region 2 persistent descriptor pool is disabled"};
        }
        const auto isRetired = [this](const RetireSet &r) noexcept { return IsRetired(r); };
        auto       acq       = state->r2DescSetCache.Acquire(
            std::move(key), descriptorWeight, usePoint, isRetired,
            [&]() -> std::variant<FrameError, VkDescriptorSet> {
                VkDescriptorSet             allocated = VK_NULL_HANDLE;
                VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                info.descriptorPool     = state->r2DescPool;
                info.descriptorSetCount = 1u;
                info.pSetLayouts        = &layout;
                VkResult status         = VK_SUCCESS;
                {
                    std::lock_guard lock(state->r2DescPoolMutex);
                    status = device.GetDeviceFn().vkAllocateDescriptorSets(device.GetNativeHandle(), &info, &allocated);
                    if (status == VK_SUCCESS) {
                        ++state->r2DescAllocatedSets;
                    }
                }
                if (status == VK_ERROR_OUT_OF_POOL_MEMORY || status == VK_ERROR_FRAGMENTED_POOL) {
                    // Evict retired sets outside r2DescPoolMutex, reset if empty, and retry once.
                    state->r2DescSetCache.EvictRetired(isRetired);
                    std::lock_guard lock(state->r2DescPoolMutex);
                    if (state->r2DescAllocatedSets == 0u && device.GetDeviceFn().vkResetDescriptorPool) {
                        device.GetDeviceFn().vkResetDescriptorPool(device.GetNativeHandle(), state->r2DescPool, 0u);
                    }
                    status = device.GetDeviceFn().vkAllocateDescriptorSets(device.GetNativeHandle(), &info, &allocated);
                    if (status == VK_SUCCESS) {
                        ++state->r2DescAllocatedSets;
                    }
                }
                if (status != VK_SUCCESS) {
                    if (status == VK_ERROR_OUT_OF_POOL_MEMORY || status == VK_ERROR_FRAGMENTED_POOL) {
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Region 2 persistent Vulkan descriptor pool exhausted"};
                    }
                    auto err = VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
                    ObserveFailure(err);
                    return err;
                }
                if (writeFn) {
                    if (auto err = writeFn(allocated)) {
                        std::lock_guard lock(state->r2DescPoolMutex);
                        device.GetDeviceFn().vkFreeDescriptorSets(device.GetNativeHandle(), state->r2DescPool, 1u, &allocated);
                        if (state->r2DescAllocatedSets > 0u) {
                            --state->r2DescAllocatedSets;
                        }
                        return std::move(*err);
                    }
                }
                return allocated;
            });
        if (auto *err = std::get_if<FrameError>(&acq)) {
            return std::move(*err);
        }
        const auto &res = std::get<BindingGroupCache<VkDescriptorSet>::AcquireResult>(acq);
        return std::make_pair(res.value, res.hit);
    }

    void VulkanRenderBackend::DrainPendingUploadSyncForGraphics(VulkanPendingGraphicsUploadSync &out) noexcept
    {
        out.bufAcquires.clear();
        out.imgAcquires.clear();
        out.uploadTimelineSema      = {};
        out.waitUploadTimelineValue = 0;

        std::lock_guard lock(state->qfotListMutex);
        out.bufAcquires.swap(state->pendingBufferAcquires);
        out.imgAcquires.swap(state->pendingImageAcquires);
        const uint64_t completed = GetTimelineRegistry().GetCompleted(GetUploadTimelineId());
        if (state->lastCopyUploadTimelineValue > completed && state->uploadTimelineSema) {
            out.uploadTimelineSema      = state->uploadTimelineSema;
            out.waitUploadTimelineValue = state->lastCopyUploadTimelineValue;
        }
    }

    void VulkanRenderBackend::RestorePendingUploadSyncFromGraphics(VulkanPendingGraphicsUploadSync &staged) noexcept
    {
        std::lock_guard lock(state->qfotListMutex);
        state->RestorePendingAcquiresLocked(staged.bufAcquires, staged.imgAcquires);
    }

    std::variant<FrameError, std::unique_ptr<IFrameContext>>
    VulkanRenderBackend::CreateNativeFrameContext(const FrameContextInit &init, TimelineId timelineId) noexcept
    {
        auto ctx = std::make_unique<VulkanFrameContext>(*this, timelineId);
        if (!ctx->InitBase(init)) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to initialize VulkanFrameContext"};
        }
        return std::unique_ptr<IFrameContext>(std::move(ctx));
    }

    FrameOperationResult VulkanRenderBackend::SubmitNativeUploads(std::span<const ResolvedUploadCommand> commands,
                                                                  const UploadRoutingDecision           &routing,
                                                                  uint64_t                               uploadValue) noexcept
    {
        // Caller (RhiRenderBackendBase::SubmitUploads) holds uploadSubmitMutex; follow strict lock DAG.
        bool hasCopyWork = false;
        for (const auto &cmd : commands) {
            if (!cmd.stagingBuffer || cmd.stagingBuffer->GetDevice() != &device) {
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload staging buffer belongs to another device"};
            }
            if (cmd.kind == UploadCommandKind::BUFFER) {
                if (!cmd.dstBuffer || cmd.dstBuffer->GetDevice() != &device) {
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload destination buffer belongs to another device"};
                }
                if (cmd.byteSize > 0u) {
                    hasCopyWork = true;
                }
            } else {
                if (!cmd.dstImage || cmd.dstImage->GetDevice() != &device) {
                    return FrameError{FrameErrorCode::WRONG_CONTEXT, "Upload destination image belongs to another device"};
                }
                const auto &fmt = GetImageFormatInfo(cmd.dstImageDesc.format);
                if (!fmt.blockSize) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vulkan image upload format has zero block size"};
                }
                const uint64_t reqAlign = LcmU64(16u, fmt.blockSize);
                if (reqAlign == 0u || reqAlign == UINT64_MAX || (cmd.stagingOffset % reqAlign) != 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                      "Vulkan image upload stagingOffset must align to lcm(16, blockSize)"};
                }
                if (cmd.rowPitch != 0u && (cmd.rowPitch % fmt.blockSize) != 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vulkan image upload rowPitch must align to format blockSize"};
                }
                hasCopyWork = true;
            }
        }

        const uint64_t completedUploadVal = GetTimelineRegistry().GetCompleted(GetUploadTimelineId());
        if (!hasCopyWork && (state->lastSubmittedUploadValue == 0u || completedUploadVal >= state->lastSubmittedUploadValue)) {
            NotifyUploadCompleted(uploadValue, false);
            return FrameOperationComplete{};
        }

        const bool useCopy     = routing.useCopyQueue && device.HasDedicatedTransferQueue() && device.GetQueue(QueueType::TRANSFER) != nullptr;
        Queue     *targetQueue = device.GetQueue(useCopy ? QueueType::TRANSFER : QueueType::GRAPHICS);
        if (!targetQueue) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan upload queue unavailable"};
        }
        const uint32_t gfxFamily      = device.GetQueueFamilyIndex(QueueType::GRAPHICS);
        const uint32_t transferFamily = useCopy ? device.GetQueueFamilyIndex(QueueType::TRANSFER) : gfxFamily;
        const uint32_t targetFamily   = useCopy ? transferFamily : gfxFamily;
        const bool     crossFamily    = useCopy && (targetFamily != gfxFamily);

        UploadCommandSlot *slot = state->AcquireUploadSlot(
            device, useCopy ? state->copyUploadSlots : state->graphicsUploadSlots, targetFamily, !useCopy, completedUploadVal);
        if (!slot) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to acquire pooled Vulkan upload command buffer"};
        }

        const auto              &fn  = device.GetDeviceFn();
        VkCommandBuffer          cmd = static_cast<VulkanCommandBuffer *>(slot->uploadCmd)->GetNativeHandle();
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (const VkResult r = fn.vkBeginCommandBuffer(cmd, &begin); r != VK_SUCCESS) {
            return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);
        }

        // Pre-copy image layout transitions.
        std::vector<VkImageMemoryBarrier2> preImgBarriers;
        for (const auto &c : commands) {
            if (c.kind != UploadCommandKind::IMAGE) {
                continue;
            }
            const VkImageAspectFlags aspect = GetImageFormatInfo(c.dstImageDesc.format).hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            VkImageMemoryBarrier2    ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask        = c.preserveContents ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_NONE;
            ib.srcAccessMask       = c.preserveContents ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : VK_ACCESS_2_NONE;
            ib.dstStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
            ib.dstAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            ib.oldLayout           = c.preserveContents ? TargetUploadedImageLayout(c.dstImageDesc) : VK_IMAGE_LAYOUT_UNDEFINED;
            ib.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image               = static_cast<VulkanImage *>(c.dstImage.Get())->GetNativeHandle();
            ib.subresourceRange    = {aspect, c.mipLevel, 1, c.arrayLayer, 1};
            preImgBarriers.push_back(ib);
        }
        if (!preImgBarriers.empty()) {
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = static_cast<uint32_t>(preImgBarriers.size());
            dep.pImageMemoryBarriers    = preImgBarriers.data();
            VulkanSync::CmdPipelineBarrier(device, cmd, dep);
        }

        // Record buffer and image copy commands directly from zero-copy staging ring.
        for (const auto &c : commands) {
            const VkBuffer vkStaging = static_cast<VulkanBuffer *>(c.stagingBuffer.Get())->GetNativeHandle();
            if (c.kind == UploadCommandKind::BUFFER) {
                if (c.byteSize == 0u) {
                    continue;
                }
                const VkBufferCopy region{c.stagingOffset, c.dstOffset, c.byteSize};
                fn.vkCmdCopyBuffer(cmd, vkStaging, static_cast<VulkanBuffer *>(c.dstBuffer.Get())->GetNativeHandle(), 1u, &region);
            } else {
                const auto              &fmt    = GetImageFormatInfo(c.dstImageDesc.format);
                const uint32_t           bw     = std::max(1u, fmt.blockWidth);
                const VkImageAspectFlags aspect = fmt.hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                VkBufferImageCopy        region{};
                region.bufferOffset      = c.stagingOffset;
                region.bufferRowLength   = c.rowPitch ? static_cast<uint32_t>((uint64_t(c.rowPitch) / fmt.blockSize) * bw) : 0u;
                region.bufferImageHeight = 0u;
                region.imageSubresource  = {aspect, c.mipLevel, c.arrayLayer, 1u};
                region.imageOffset       = {c.imageOffset.x, c.imageOffset.y, c.imageOffset.z};
                region.imageExtent       = {c.imageExtent.width, c.imageExtent.height, c.imageExtent.depth};
                fn.vkCmdCopyBufferToImage(cmd, vkStaging, static_cast<VulkanImage *>(c.dstImage.Get())->GetNativeHandle(),
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
            }
        }

        // Post-copy release (CopyQueue) or visibility (GraphicsQueue) barriers.
        std::vector<VkBufferMemoryBarrier2>     postBufBarriers;
        std::vector<VkImageMemoryBarrier2>      postImgBarriers;
        std::vector<VulkanPendingBufferAcquire> newBufAcquires;
        std::vector<VulkanPendingImageAcquire>  newImgAcquires;
        for (const auto &c : commands) {
            if (c.kind == UploadCommandKind::BUFFER) {
                if (c.byteSize == 0u) {
                    continue;
                }
                VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
                bb.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                bb.srcAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                bb.dstStageMask        = crossFamily ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                bb.dstAccessMask       = crossFamily ? VK_ACCESS_2_NONE : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
                bb.srcQueueFamilyIndex = crossFamily ? targetFamily : VK_QUEUE_FAMILY_IGNORED;
                bb.dstQueueFamilyIndex = crossFamily ? gfxFamily : VK_QUEUE_FAMILY_IGNORED;
                bb.buffer              = static_cast<VulkanBuffer *>(c.dstBuffer.Get())->GetNativeHandle();
                bb.offset              = c.dstOffset;
                bb.size                = c.byteSize;
                postBufBarriers.push_back(bb);
                if (crossFamily) {
                    newBufAcquires.push_back({c.dstBuffer, c.dstOffset, c.byteSize});
                }
            } else {
                const VkImageAspectFlags aspect    = GetImageFormatInfo(c.dstImageDesc.format).hasDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                const VkImageLayout      newLayout = TargetUploadedImageLayout(c.dstImageDesc);
                VkImageMemoryBarrier2    ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                ib.srcStageMask        = VK_PIPELINE_STAGE_2_COPY_BIT;
                ib.srcAccessMask       = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                ib.dstStageMask        = crossFamily ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                ib.dstAccessMask       = crossFamily ? VK_ACCESS_2_NONE : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
                ib.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                ib.newLayout           = newLayout;
                ib.srcQueueFamilyIndex = crossFamily ? targetFamily : VK_QUEUE_FAMILY_IGNORED;
                ib.dstQueueFamilyIndex = crossFamily ? gfxFamily : VK_QUEUE_FAMILY_IGNORED;
                ib.image               = static_cast<VulkanImage *>(c.dstImage.Get())->GetNativeHandle();
                ib.subresourceRange    = {aspect, c.mipLevel, 1u, c.arrayLayer, 1u};
                postImgBarriers.push_back(ib);
                if (crossFamily) {
                    newImgAcquires.push_back({c.dstImage, newLayout, c.mipLevel, c.arrayLayer, aspect});
                }
            }
        }
        if (!postBufBarriers.empty() || !postImgBarriers.empty()) {
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.bufferMemoryBarrierCount = static_cast<uint32_t>(postBufBarriers.size());
            dep.pBufferMemoryBarriers    = postBufBarriers.data();
            dep.imageMemoryBarrierCount  = static_cast<uint32_t>(postImgBarriers.size());
            dep.pImageMemoryBarriers     = postImgBarriers.data();
            VulkanSync::CmdPipelineBarrier(device, cmd, dep);
        }

        if (const VkResult r = fn.vkEndCommandBuffer(cmd); r != VK_SUCCESS) {
            return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);
        }

        const uint64_t prevUploadVal = state->lastSubmittedUploadValue;
        const bool     switchedQueue =
            prevUploadVal > 0u && state->lastUploadFamily != UINT32_MAX && state->lastUploadFamily != targetFamily &&
            prevUploadVal > GetTimelineRegistry().GetCompleted(GetUploadTimelineId());

        std::vector<VulkanPendingBufferAcquire> preBufAcquires;
        std::vector<VulkanPendingImageAcquire>  preImgAcquires;
        QueueSubmitResult                       submitRes{};
        SubmitInfo                              submit{};

        if (useCopy) {
            std::lock_guard clock(GetCopyQueueMutex());
            if (switchedQueue) {
                submit.waitSemaphores.push_back({state->uploadTimelineSema.Get(), prevUploadVal, PipelineStageBit::TOP});
            }
            submit.commandBuffers.push_back(slot->uploadCmd);
            submit.signalSemaphores.push_back({state->uploadTimelineSema.Get(), uploadValue, PipelineStageBit::TRANSFER});
            submitRes = targetQueue->TrySubmit(submit);
            if (submitRes.status == QueueSubmitStatus::ACCEPTED) {
                std::lock_guard qlock(state->qfotListMutex);
                for (auto &ba : newBufAcquires) {
                    state->AddOrReplaceBufferAcquireLocked(std::move(ba));
                }
                for (auto &ia : newImgAcquires) {
                    state->AddOrReplaceImageAcquireLocked(std::move(ia));
                }
                state->lastCopyUploadTimelineValue = uploadValue;
            }
        } else {
            std::lock_guard glock(GetGraphicsQueueMutex());
            uint64_t        pendingCopyVal = 0;
            {
                std::lock_guard qlock(state->qfotListMutex);
                preBufAcquires.swap(state->pendingBufferAcquires);
                preImgAcquires.swap(state->pendingImageAcquires);
                pendingCopyVal = state->lastCopyUploadTimelineValue;
            }
            if (!preBufAcquires.empty() || !preImgAcquires.empty()) {
                VkCommandBuffer qfotNative = static_cast<VulkanCommandBuffer *>(slot->qfotCmd)->GetNativeHandle();
                if (const VkResult r = fn.vkBeginCommandBuffer(qfotNative, &begin); r != VK_SUCCESS) {
                    std::lock_guard qlock(state->qfotListMutex);
                    state->RestorePendingAcquiresLocked(preBufAcquires, preImgAcquires);
                    return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);
                }
                RecordQfotAcquires(device, qfotNative, device.GetQueueFamilyIndex(QueueType::TRANSFER), gfxFamily, preBufAcquires, preImgAcquires);
                if (const VkResult r = fn.vkEndCommandBuffer(qfotNative); r != VK_SUCCESS) {
                    std::lock_guard qlock(state->qfotListMutex);
                    state->RestorePendingAcquiresLocked(preBufAcquires, preImgAcquires);
                    return VulkanFrameError(r, FrameErrorCode::ENCODE_FAILED);
                }
                submit.commandBuffers.push_back(slot->qfotCmd);
            }
            submit.commandBuffers.push_back(slot->uploadCmd);
            const uint64_t curCompleted = GetTimelineRegistry().GetCompleted(GetUploadTimelineId());
            const uint64_t waitVal = std::max(switchedQueue ? prevUploadVal : uint64_t{0},
                                              (!preBufAcquires.empty() || !preImgAcquires.empty()) ? pendingCopyVal : uint64_t{0});
            if (waitVal > curCompleted) {
                submit.waitSemaphores.push_back({state->uploadTimelineSema.Get(), waitVal, PipelineStageBit::TOP});
            }
            submit.signalSemaphores.push_back({state->uploadTimelineSema.Get(), uploadValue, PipelineStageBit::BOTTOM});
            submitRes = targetQueue->TrySubmit(submit);
            if (submitRes.status != QueueSubmitStatus::ACCEPTED && (!preBufAcquires.empty() || !preImgAcquires.empty())) {
                std::lock_guard qlock(state->qfotListMutex);
                state->RestorePendingAcquiresLocked(preBufAcquires, preImgAcquires);
            }
        }

        if (submitRes.status != QueueSubmitStatus::ACCEPTED) {
            return FrameError{submitRes.error.code == GpuErrorCode::DEVICE_LOST ? FrameErrorCode::DEVICE_LOST : FrameErrorCode::SUBMIT_REJECTED,
                              "Vulkan upload submission failed", submitRes.error};
        }

        // Bump bindingVersion so BindingGroupCache naturally misses on in-place asset hot-reload.
        InFlightUpload inFlight{};
        inFlight.uploadValue = uploadValue;
        inFlight.queueFamily = targetFamily;
        inFlight.isCopyQueue = useCopy;
        for (const auto &c : commands) {
            if (c.stagingBuffer) {
                inFlight.pinnedBuffers.push_back(c.stagingBuffer);
            }
            if (c.kind == UploadCommandKind::BUFFER && c.dstBuffer) {
                static_cast<VulkanBuffer *>(c.dstBuffer.Get())->BumpBindingVersion();
                inFlight.pinnedBuffers.push_back(c.dstBuffer);
            } else if (c.kind == UploadCommandKind::IMAGE && c.dstImage) {
                static_cast<VulkanImage *>(c.dstImage.Get())->BumpBindingVersion();
                inFlight.pinnedImages.push_back(c.dstImage);
            }
        }
        for (auto &ba : preBufAcquires) {
            inFlight.pinnedBuffers.push_back(std::move(ba.buffer));
        }
        for (auto &ia : preImgAcquires) {
            inFlight.pinnedImages.push_back(std::move(ia.image));
        }

        slot->inFlightUploadValue       = uploadValue;
        state->lastUploadFamily         = targetFamily;
        state->lastSubmittedUploadValue = uploadValue;

        {
            std::lock_guard lock(state->uploadStateMutex);
            state->inFlightUploads.push_back(std::move(inFlight));
        }
        return FrameOperationComplete{};
    }

    void VulkanRenderBackend::OnWaitIdle() noexcept
    {
        if (Queue *transfer = device.GetQueue(QueueType::TRANSFER)) {
            std::lock_guard clock(GetCopyQueueMutex());
            transfer->WaitIdle();
        }
        if (Queue *graphics = device.GetQueue(QueueType::GRAPHICS)) {
            std::lock_guard glock(GetGraphicsQueueMutex());
            graphics->WaitIdle();
        }

        std::vector<InFlightUpload> retired;
        uint64_t                    maxCompleted = 0;
        {
            std::lock_guard lock(state->uploadStateMutex);
            while (!state->inFlightUploads.empty()) {
                maxCompleted = std::max(maxCompleted, state->inFlightUploads.front().uploadValue);
                retired.push_back(std::move(state->inFlightUploads.front()));
                state->inFlightUploads.pop_front();
            }
        }
        retired.clear();
        if (maxCompleted > 0u) {
            NotifyUploadCompleted(maxCompleted, false);
        }
    }

} // namespace sky::aurora
