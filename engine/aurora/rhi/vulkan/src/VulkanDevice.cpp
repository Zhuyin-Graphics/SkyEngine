//
// Created by blues on 2026/3/29.
//

#include <VulkanDevice.h>
#include <common/FrameTransientPool.h>
#include <common/RhiRenderBackendBase.h>

#include "VulkanAllocationCallbacks.h"
#include "VulkanBindlessTable.h"
#include "VulkanDeviceCapabilities.h"
#include "rdg/VulkanGraphResources.h"
#include "rdg/VulkanRenderPassCache.h"
#include <VulkanCommandPool.h>
#include <VulkanConversion.h>
#include <VulkanFence.h>
#include <VulkanInstance.h>
#include <VulkanSemaphore.h>
#include <VulkanSwapChain.h>
#include <algorithm>
#include <core/logger/Logger.h>
#include <cstring>
#include <rdg/VulkanRenderBackend.h>
#include <thread>
#include <vector>

static const char *TAG                          = "AuroraVulkan";
static const char *PORTABILITY_SUBSET_EXTENSION = "VK_KHR_portability_subset";

namespace sky::aurora {

    VulkanCachedFramebuffer::VulkanCachedFramebuffer(VulkanDevice &device, std::shared_ptr<VulkanCachedRenderPass> pass, VkFramebuffer fb) noexcept
        : device(device), renderPass(std::move(pass)), handle(fb)
    {
    }

    VulkanCachedFramebuffer::~VulkanCachedFramebuffer()
    {
        if (handle != VK_NULL_HANDLE) {
            device.GetDeviceFn().vkDestroyFramebuffer(device.GetNativeHandle(), handle, GetVulkanAllocationCallbacks());
        }
    }

    void VulkanFramebufferKey::FinalizeHash() noexcept
    {
        uint64_t h             = 0xcbf29ce484222325ull;
        h                      = detail::MixHash64(h, renderPassIdentity);
        h                      = detail::MixHash64(h, static_cast<uint64_t>(std::hash<VkRenderPass>{}(renderPassHandle)));
        h                      = detail::MixHash64(h, (uint64_t(width) << 32) | height);
        h                      = detail::MixHash64(h, (uint64_t(layers) << 32) | attachmentCount);
        const uint32_t clamped = std::min<uint32_t>(attachmentCount, MAX_VULKAN_RENDER_PASS_ATTACHMENTS);
        for (uint32_t i = 0; i < clamped; ++i) {
            const auto &att = attachments[i];
            h               = detail::MixHash64(h, att.imageId);
            h               = detail::MixHash64(h, (uint64_t(att.view.viewType) << 32) | att.view.aspectMask);
            h               = detail::MixHash64(h, (uint64_t(att.view.baseMip) << 32) | att.view.mipCount);
            h               = detail::MixHash64(h, (uint64_t(att.view.baseLayer) << 32) | att.view.layerCount);
        }
        hash = h;
    }

    bool VulkanFramebufferKey::operator==(const VulkanFramebufferKey &other) const noexcept
    {
        if (hash != other.hash || renderPassIdentity != other.renderPassIdentity || renderPassHandle != other.renderPassHandle ||
            width != other.width || height != other.height || layers != other.layers || attachmentCount != other.attachmentCount) {
            return false;
        }
        const uint32_t clamped = std::min<uint32_t>(attachmentCount, MAX_VULKAN_RENDER_PASS_ATTACHMENTS);
        for (uint32_t i = 0; i < clamped; ++i) {
            if (attachments[i] != other.attachments[i]) {
                return false;
            }
        }
        return true;
    }

    VulkanDevice::VulkanDevice(VulkanInstance &inst)
        : bindlessTable(std::make_unique<VulkanBindlessTable>(*this))
        , renderPassCache(std::make_unique<VulkanRenderPassCache>(*this))
        , framebufferCache(1024)
        , instance(inst)
    {
    }

    std::variant<FrameError, VulkanFramebufferEntry>
    VulkanDevice::AcquireFramebuffer(VulkanFramebufferKey key, std::shared_ptr<VulkanCachedRenderPass> renderPass, std::span<const VkImageView> views)
    {
        if (!renderPass || !renderPass->handle || key.attachmentCount != views.size() || key.attachmentCount > MAX_VULKAN_RENDER_PASS_ATTACHMENTS) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid Vulkan framebuffer cache parameters"};
        }
        key.renderPassIdentity = renderPass->identity;
        key.renderPassHandle   = renderPass->handle;
        key.FinalizeHash();

        const uint32_t attachmentCount = key.attachmentCount;
        const uint32_t width           = key.width;
        const uint32_t height          = key.height;
        const uint32_t layers          = key.layers;
        return framebufferCache.Acquire(std::move(key), [&]() -> std::variant<FrameError, VulkanFramebufferEntry> {
            VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            info.renderPass      = renderPass->handle;
            info.attachmentCount = attachmentCount;
            info.pAttachments    = views.data();
            info.width           = width;
            info.height          = height;
            info.layers          = layers;
            VkFramebuffer fb     = VK_NULL_HANDLE;
            const auto    status = deviceFn.vkCreateFramebuffer(device, &info, GetVulkanAllocationCallbacks(), &fb);
            if (status != VK_SUCCESS) {
                return VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
            }
            return std::make_shared<VulkanCachedFramebuffer>(*this, renderPass, fb);
        });
    }

    void VulkanDevice::InvalidateImageFramebuffers(uint64_t imageId) noexcept
    {
        if (!imageId) {
            return;
        }
        // FrameObjectCache::EraseIf destroys evicted VkFramebuffers synchronously outside the cache lock.
        (void)framebufferCache.EraseIf([imageId](const VulkanFramebufferKey &key, const VulkanFramebufferEntry &) noexcept {
            const uint32_t clamped = std::min<uint32_t>(key.attachmentCount, MAX_VULKAN_RENDER_PASS_ATTACHMENTS);
            for (uint32_t i = 0; i < clamped; ++i) {
                if (key.attachments[i].imageId == imageId) {
                    return true;
                }
            }
            return false;
        });
    }

    VulkanDevice::~VulkanDevice()
    {
        WaitIdle();
        if (bindlessTable)
            bindlessTable->Shutdown();
        pipelineCache.Clear();
        computePipelineCache.Clear();
        if (vkPipelineCache != VK_NULL_HANDLE && device != VK_NULL_HANDLE && deviceFn.vkDestroyPipelineCache != nullptr) {
            deviceFn.vkDestroyPipelineCache(device, vkPipelineCache, GetVulkanAllocationCallbacks());
            vkPipelineCache = VK_NULL_HANDLE;
        }
        framebufferCache.Clear();
        transientPool.reset();
        bindlessTable.reset();
        renderPassCache.reset();
        for (auto &q : queues) {
            q.reset();
        }
        if (allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(allocator);
            allocator = VK_NULL_HANDLE;
        }
        if (device != VK_NULL_HANDLE && deviceFn.vkDestroyDevice != nullptr) {
            deviceFn.vkDestroyDevice(device, GetVulkanAllocationCallbacks());
        }
    }

    bool VulkanDevice::OnInit(const DeviceInit &init)
    {
        transientPool = std::make_unique<FrameTransientPool>(
            *this, FrameTransientPoolLimits{.bytes = init.transientPoolBytes, .aliasingMode = init.transientAliasingMode});
        dynamicRenderingRequested = instance.GetConfig().dynamicRendering;
        gpu                       = instance.GetActiveGpu();
        if (gpu == VK_NULL_HANDLE) {
            LOG_E(TAG, "no physical device available");
            return false;
        }

        const auto &instFn = instance.GetInstanceFn();
        instFn.vkGetPhysicalDeviceProperties2(gpu, &gpuProperties);
        instFn.vkGetPhysicalDeviceMemoryProperties(gpu, &memoryProperties);
        const auto apiVersion = gpuProperties.properties.apiVersion;
        LOG_I(TAG, "physical device Vulkan API: %u.%u.%u", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion),
              VK_API_VERSION_PATCH(apiVersion));

        if (!CreateDevice()) {
            return false;
        }

        if (!CreateAllocator()) {
            return false;
        }

        if (descriptorIndexingEnabled) {
            VkPhysicalDeviceDescriptorIndexingProperties indexingProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
            VkPhysicalDeviceProperties2                  props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &indexingProps};
            instFn.vkGetPhysicalDeviceProperties2(gpu, &props2);
            const uint32_t minResLimit = std::min({indexingProps.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                                   indexingProps.maxPerStageDescriptorUpdateAfterBindStorageImages,
                                                   indexingProps.maxPerStageDescriptorUpdateAfterBindStorageBuffers});
            const uint32_t maxSmp      = std::min<uint32_t>(256u, indexingProps.maxPerStageDescriptorUpdateAfterBindSamplers);
            const uint32_t stageBudget =
                indexingProps.maxPerStageUpdateAfterBindResources > maxSmp ? (indexingProps.maxPerStageUpdateAfterBindResources - maxSmp) : 0u;
            const uint32_t maxResNoUbo = std::min<uint32_t>({4096u, minResLimit, stageBudget / 3u});
            const uint32_t maxResWithUbo =
                std::min<uint32_t>({4096u, minResLimit, stageBudget / 4u, indexingProps.maxPerStageDescriptorUpdateAfterBindUniformBuffers});
            const bool     supportUniforms = descriptorIndexingUniforms && maxResWithUbo >= maxResNoUbo && maxResWithUbo > 0u;
            const uint32_t maxRes          = supportUniforms ? maxResWithUbo : maxResNoUbo;
            if (maxRes > 0u && maxSmp > 0u) {
                if (!bindlessTable->InitDescriptorIndexing(maxRes, maxSmp, supportUniforms)) {
                    LOG_W(TAG, "failed to initialize Vulkan descriptor indexing bindless table");
                }
            }
        }

        cachedFormatPropsFn      = instFn.vkGetPhysicalDeviceFormatProperties;
        cachedProps2Fn           = instFn.vkGetPhysicalDeviceProperties2;
        cachedImageFormatPropsFn = instFn.vkGetPhysicalDeviceImageFormatProperties;
        cachedDepthResolveModes  = 0;
        if (depthStencilResolveEnabled) {
            VkPhysicalDeviceDepthStencilResolveProperties resolve{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
            VkPhysicalDeviceProperties2                   props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &resolve};
            instFn.vkGetPhysicalDeviceProperties2(gpu, &props2);
            cachedDepthResolveModes = resolve.supportedDepthResolveModes;
        }
        for (uint32_t i = 0; i < static_cast<uint32_t>(PixelFormat::MAX); ++i)
            cachedFormatFeatures[i] = GetFormatFeatureFlags(static_cast<PixelFormat>(i));
        hasCachedCapabilities = true;

        LOG_I(TAG, "VkDevice created on GPU: %s", gpuProperties.properties.deviceName);
        return true;
    }

    void VulkanDevice::UpdateDeviceCaps()
    {
        capability.maxThreads         = std::max(std::thread::hardware_concurrency(), 1U);
        capability.anisotropyEnable   = gpuFeatures.samplerAnisotropy == VK_TRUE;
        feature.multiDrawIndirect     = gpuFeatures.multiDrawIndirect == VK_TRUE;
        feature.firstInstanceIndirect = gpuFeatures.drawIndirectFirstInstance == VK_TRUE;

        capability.minUniformBufferOffsetAlignment = gpuProperties.properties.limits.minUniformBufferOffsetAlignment;
        capability.minStorageBufferOffsetAlignment = gpuProperties.properties.limits.minStorageBufferOffsetAlignment;

        // Vulkan 1.1 negative viewport unifies FrameGraph clip space to +Y up across all backends.
        capability.clipSpaceYDown                = false;
        capability.supportsTransientHeapAliasing = allocator != VK_NULL_HANDLE && deviceFn.vkCreateImage != nullptr &&
                                                   deviceFn.vkGetImageMemoryRequirements != nullptr && deviceFn.vkCreateBuffer != nullptr &&
                                                   deviceFn.vkDestroyBuffer != nullptr && deviceFn.vkGetBufferMemoryRequirements != nullptr;

        capability.isUMA                             = false;
        capability.supportsMemoryless                = false;
        capability.supportsDynamicRenderingLocalRead = dynamicRenderingLocalRead;
        const bool tileLocalRead                     = !dynamicRenderingEnabled || dynamicRenderingLocalRead;
        capability.supportsTileLocalRead             = tileLocalRead;
        capability.supportsDepthTileLocalRead        = tileLocalRead;
        capability.tileLocalReadRequiresAlignedSlots = false;
        feature.framebufferFetch                     = tileLocalRead;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
            const auto flags = memoryProperties.memoryTypes[i].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                capability.isUMA = true;
            }
            if (flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
                capability.supportsMemoryless = true;
            }
        }

        capability.bindlessCapability   = bindlessTable ? bindlessTable->GetCapability() : BindlessCapability::NONE;
        capability.maxBindlessResources = bindlessTable ? bindlessTable->MaxResources() : 0u;
        capability.maxBindlessSamplers  = bindlessTable ? bindlessTable->MaxSamplers() : 0u;

        LOG_I(TAG, "sampler anisotropy: %s", capability.anisotropyEnable ? "enabled" : "disabled");
        LOG_I(TAG, "isUMA: %s, bindless: %u (res=%u smp=%u)", capability.isUMA ? "yes" : "no", static_cast<unsigned>(capability.bindlessCapability),
              capability.maxBindlessResources, capability.maxBindlessSamplers);
    }

    std::string VulkanDevice::GetDeviceInfo() const
    {
        return gpuProperties.properties.deviceName;
    }

    void VulkanDevice::WaitIdle() const
    {
        if (device != VK_NULL_HANDLE && deviceFn.vkDeviceWaitIdle != nullptr) {
            deviceFn.vkDeviceWaitIdle(device);
        }
    }

    bool VulkanDevice::CreateDevice()
    {
        const auto &instFn = instance.GetInstanceFn();
        enabledExtensions.clear();

        uint32_t extensionCount = 0;
        instFn.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> supportedExtensions(extensionCount);
        if (extensionCount > 0) {
            instFn.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &extensionCount, supportedExtensions.data());
        }
        LOG_I(TAG, "device reports %u extensions", extensionCount);
        for (const auto &extension : supportedExtensions) {
            LOG_I(TAG, "device extension: %s (spec %u)", extension.extensionName, extension.specVersion);
        }
        bool hasMemorylessAttachment = false;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
            if ((memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0) {
                hasMemorylessAttachment = true;
                break;
            }
        }
        const VulkanConfig     &effectiveConfig = instance.GetConfig();
        VulkanDeviceNegotiation negotiated;
        if (const auto *error = NegotiateVulkanDevice(instFn.vkGetPhysicalDeviceFeatures2, gpu, gpuProperties.properties.apiVersion,
                                                      supportedExtensions, negotiated, effectiveConfig, hasMemorylessAttachment)) {
            LOG_E(TAG, "%s", error);
            return false;
        }
        gpuFeatures                = negotiated.enabledCore;
        synchronization2Enabled    = negotiated.synchronization2;
        dynamicRenderingSupported  = negotiated.dynamicRenderingSupported;
        dynamicRenderingEnabled    = negotiated.dynamicRendering;
        dynamicRenderingLocalRead  = negotiated.dynamicRenderingLocalRead;
        depthStencilResolveEnabled = negotiated.depthStencilResolve;
        storeOpNone                = negotiated.storeOpNone;
        enabledExtensions          = negotiated.extensions;

        VkPhysicalDeviceDescriptorIndexingFeatures descriptorIndexingFeature{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
        descriptorIndexingEnabled  = false;
        descriptorIndexingUniforms = false;
        if (effectiveConfig.allowDescriptorIndexing &&
            NegotiateVulkanDescriptorIndexing(instFn.vkGetPhysicalDeviceFeatures2, gpu, gpuProperties.properties.apiVersion, supportedExtensions,
                                              descriptorIndexingFeature, enabledExtensions)) {
            // Query optional uniform-buffer update-after-bind separately so we never enable an unsupported bit.
            VkPhysicalDeviceDescriptorIndexingFeatures probe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
            VkPhysicalDeviceFeatures2                  probe2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &probe};
            instFn.vkGetPhysicalDeviceFeatures2(gpu, &probe2);
            if (probe.descriptorBindingUniformBufferUpdateAfterBind == VK_TRUE && probe.shaderUniformBufferArrayNonUniformIndexing == VK_TRUE) {
                descriptorIndexingFeature.descriptorBindingUniformBufferUpdateAfterBind = VK_TRUE;
                descriptorIndexingFeature.shaderUniformBufferArrayNonUniformIndexing    = VK_TRUE;
                descriptorIndexingUniforms                                              = true;
            }
            descriptorIndexingEnabled = true;
        }

        // enumerate queue families
        uint32_t queueFamilyCount = 0;
        instFn.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queueFamilyCount, nullptr);
        if (queueFamilyCount == 0) {
            LOG_E(TAG, "no queue family found");
            return false;
        }

        std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
        instFn.vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queueFamilyCount, queueFamilies.data());

        // find dedicated queue families
        graphicsQueueFamily = UINT32_MAX;
        computeQueueFamily  = UINT32_MAX;
        transferQueueFamily = UINT32_MAX;

        for (uint32_t i = 0; i < queueFamilyCount; ++i) {
            const auto &props = queueFamilies[i];
            LOG_I(TAG, "queue family %u: count=%u flags=0x%x", i, props.queueCount, props.queueFlags);

            if ((props.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && graphicsQueueFamily == UINT32_MAX) {
                graphicsQueueFamily = i;
            }
            // prefer a dedicated compute queue (no graphics bit)
            if ((props.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0 && (props.queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0 &&
                computeQueueFamily == UINT32_MAX) {
                computeQueueFamily = i;
            }
            // prefer a dedicated transfer queue (no graphics or compute bit)
            if (effectiveConfig.allowDedicatedTransferQueue && (props.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0 &&
                (props.queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0 && (props.queueFlags & VK_QUEUE_COMPUTE_BIT) == 0 &&
                transferQueueFamily == UINT32_MAX) {
                transferQueueFamily = i;
            }
        }

        // fallback: use graphics queue family for compute / transfer
        if (computeQueueFamily == UINT32_MAX) {
            computeQueueFamily = graphicsQueueFamily;
        }
        dedicatedTransferQueue =
            effectiveConfig.allowDedicatedTransferQueue && transferQueueFamily != UINT32_MAX && transferQueueFamily != graphicsQueueFamily;
        if (!dedicatedTransferQueue) {
            transferQueueFamily = graphicsQueueFamily;
        }

        if (graphicsQueueFamily == UINT32_MAX) {
            LOG_E(TAG, "no graphics queue family found");
            return false;
        }

        // build unique queue create infos
        std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
        float                                queuePriority = 1.0f;

        auto addQueue = [&](uint32_t family) {
            for (const auto &info : queueCreateInfos) {
                if (info.queueFamilyIndex == family) {
                    return;
                }
            }
            VkDeviceQueueCreateInfo queueInfo = {};
            queueInfo.sType                   = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            queueInfo.queueFamilyIndex        = family;
            queueInfo.queueCount              = 1;
            queueInfo.pQueuePriorities        = &queuePriority;
            queueCreateInfos.push_back(queueInfo);
        };

        addQueue(graphicsQueueFamily);
        addQueue(computeQueueFamily);
        addQueue(transferQueueFamily);

        // device extensions
        if (!HasVulkanDeviceExtension(supportedExtensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            LOG_E(TAG, "Presentation requires VK_KHR_swapchain");
            return false;
        }
        enabledExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (HasVulkanDeviceExtension(supportedExtensions, PORTABILITY_SUBSET_EXTENSION)) {
            enabledExtensions.push_back(PORTABILITY_SUBSET_EXTENSION);
        }

        VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
        swapchainMaintenance = NegotiateVulkanSwapchainMaintenance(instFn.vkGetPhysicalDeviceFeatures2, gpu, instance.HasSurfaceMaintenance(),
                                                                   supportedExtensions, maintenance, enabledExtensions);
        for (const char *extension : enabledExtensions)
            LOG_I(TAG, "enabled device extension: %s", extension);
        LOG_I(TAG, "enabled rendering paths: dynamic=%u render-pass2=1", dynamicRenderingEnabled);

        if (swapchainMaintenance) {
            AppendVulkanDeviceFeature(negotiated, &maintenance);
        }
        if (descriptorIndexingEnabled) {
            AppendVulkanDeviceFeature(negotiated, &descriptorIndexingFeature);
        }

        VkDeviceCreateInfo createInfo      = {};
        createInfo.sType                   = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        createInfo.pNext                   = &negotiated.draw;
        createInfo.queueCreateInfoCount    = static_cast<uint32_t>(queueCreateInfos.size());
        createInfo.pQueueCreateInfos       = queueCreateInfos.data();
        createInfo.enabledExtensionCount   = static_cast<uint32_t>(enabledExtensions.size());
        createInfo.ppEnabledExtensionNames = enabledExtensions.data();
        createInfo.pEnabledFeatures        = &gpuFeatures;

        VkResult result = instFn.vkCreateDevice(gpu, &createInfo, GetVulkanAllocationCallbacks(), &device);
        if (result != VK_SUCCESS) {
            LOG_E(TAG, "failed to create VkDevice, error: %d", result);
            return false;
        }

        // Load device-level function pointers
        LoadDeviceFunctions(instFn.vkGetDeviceProcAddr, device, deviceFn, gpuProperties.properties.apiVersion, dynamicRenderingEnabled,
                            dynamicRenderingLocalRead, synchronization2Enabled);
        if (!HasVulkanRequiredFunctions(deviceFn, false, false)) {
            LOG_E(TAG, "required Vulkan 1.2 timeline semaphore or renderPass2 entry points are missing");
            return false;
        }
        if (synchronization2Enabled && (!deviceFn.vkQueueSubmit2 || !deviceFn.vkCmdPipelineBarrier2)) {
            LOG_W(TAG, "synchronization2 entry points unavailable; using VulkanSync sync1 exit");
            synchronization2Enabled = false;
        }
        if (dynamicRenderingEnabled && (!deviceFn.vkCmdBeginRendering || !deviceFn.vkCmdEndRendering)) {
            LOG_W(TAG, "dynamic rendering entry points are unavailable; using RenderPass2");
            dynamicRenderingEnabled   = false;
            dynamicRenderingLocalRead = false;
        }
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        if (dynamicRenderingLocalRead && (!deviceFn.vkCmdSetRenderingAttachmentLocations || !deviceFn.vkCmdSetRenderingInputAttachmentIndices)) {
            LOG_W(TAG, "dynamic rendering local read entry points are unavailable; disabling local read");
            dynamicRenderingLocalRead = false;
        }
#endif
        LOG_I(TAG, "Vulkan 1.2 tiers: sync2=%s dynamic=%s localRead=%s depthResolve=%s dedicatedTransfer=%s",
              synchronization2Enabled ? "yes" : "sync1", dynamicRenderingEnabled ? "yes" : "no", dynamicRenderingLocalRead ? "yes" : "no",
              depthStencilResolveEnabled ? "yes" : "no", dedicatedTransferQueue ? "yes" : "no");

        vkPipelineCache = VK_NULL_HANDLE;
        if (deviceFn.vkCreatePipelineCache != nullptr) {
            VkPipelineCacheCreateInfo cacheCI = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            const VkResult cacheResult        = deviceFn.vkCreatePipelineCache(device, &cacheCI, GetVulkanAllocationCallbacks(), &vkPipelineCache);
            if (cacheResult != VK_SUCCESS) {
                LOG_W(TAG, "failed to create VkPipelineCache, VkResult=%d; continuing without pipeline cache", static_cast<int>(cacheResult));
                vkPipelineCache = VK_NULL_HANDLE;
            }
        }

        // retrieve queues
        VkQueue graphicsQueue = VK_NULL_HANDLE;
        VkQueue computeQueue  = VK_NULL_HANDLE;
        deviceFn.vkGetDeviceQueue(device, graphicsQueueFamily, 0, &graphicsQueue);
        deviceFn.vkGetDeviceQueue(device, computeQueueFamily, 0, &computeQueue);

        queues[static_cast<size_t>(QueueType::GRAPHICS)] =
            std::make_unique<VulkanQueue>(*this, QueueType::GRAPHICS, graphicsQueue, graphicsQueueFamily);
        queues[static_cast<size_t>(QueueType::COMPUTE)] = std::make_unique<VulkanQueue>(*this, QueueType::COMPUTE, computeQueue, computeQueueFamily);
        if (dedicatedTransferQueue) {
            VkQueue transferQueue = VK_NULL_HANDLE;
            deviceFn.vkGetDeviceQueue(device, transferQueueFamily, 0, &transferQueue);
            queues[static_cast<size_t>(QueueType::TRANSFER)] =
                std::make_unique<VulkanQueue>(*this, QueueType::TRANSFER, transferQueue, transferQueueFamily);
        } else {
            queues[static_cast<size_t>(QueueType::TRANSFER)].reset();
        }

        return true;
    }

    bool VulkanDevice::CreateAllocator()
    {
        VmaVulkanFunctions vulkanFunctions    = {};
        vulkanFunctions.vkGetInstanceProcAddr = instance.GetGlobalFn().vkGetInstanceProcAddr;
        vulkanFunctions.vkGetDeviceProcAddr   = instance.GetInstanceFn().vkGetDeviceProcAddr;

        VmaAllocatorCreateInfo allocatorCI = {};
        allocatorCI.physicalDevice         = gpu;
        allocatorCI.device                 = device;
        allocatorCI.instance               = instance.GetNativeHandle();
        allocatorCI.pAllocationCallbacks   = GetVulkanAllocationCallbacks();
        allocatorCI.pVulkanFunctions       = &vulkanFunctions;
        allocatorCI.vulkanApiVersion       = gpuProperties.properties.apiVersion;
#if SKY_PLATFORM_ANDROID
        // Android's VMA build supports API versions through 1.3.
        allocatorCI.vulkanApiVersion = std::min(allocatorCI.vulkanApiVersion, VK_API_VERSION_1_3);
#endif

        const VkResult res = vmaCreateAllocator(&allocatorCI, &allocator);
        if (res != VK_SUCCESS) {
            LOG_E(TAG, "vmaCreateAllocator failed: %d", res);
            return false;
        }
        return true;
    }

    uint32_t VulkanDevice::GetQueueFamilyIndex(QueueType type) const
    {
        switch (type) {
        case QueueType::COMPUTE: return computeQueueFamily;
        case QueueType::TRANSFER: return transferQueueFamily;
        default: return graphicsQueueFamily;
        }
    }

    Queue *VulkanDevice::GetQueue(QueueType type)
    {
        return queues[static_cast<size_t>(type)].get();
    }

    CommandPool *VulkanDevice::CreateCommandPool(QueueType type)
    {
        auto *pool = new VulkanCommandPool(*this, GetQueueFamilyIndex(type));
        if (!pool->Init()) {
            delete pool;
            return nullptr;
        }
        return pool;
    }

    std::variant<FrameError, std::unique_ptr<IRenderBackend>> VulkanDevice::CreateRenderBackend(const RenderBackendInit &init)
    {
        if (auto err = ValidateRenderBackendInit(init)) {
            return std::move(*err);
        }
        auto backend = std::make_unique<VulkanRenderBackend>(*this);
        if (!backend->InitBase(init))
            return FrameError{FrameErrorCode::INVALID_STATE, "Failed to initialize VulkanRenderBackend"};
        return std::unique_ptr<IRenderBackend>(std::move(backend));
    }

    Fence *VulkanDevice::CreateFence(const Fence::Descriptor &desc)
    {
        auto *fence = new VulkanFence(*this);
        if (!fence->Init(desc)) {
            delete fence;
            return nullptr;
        }
        return fence;
    }

    Semaphore *VulkanDevice::CreateSema(const Semaphore::Descriptor &desc)
    {
        auto *semaphore = new VulkanSemaphore(*this);
        if (!semaphore->Init(desc)) {
            delete semaphore;
            return nullptr;
        }
        return semaphore;
    }

    Buffer *VulkanDevice::CreateBuffer(const Buffer::Descriptor &desc)
    {
        auto *buf = new VulkanBuffer(*this);
        if (!buf->Init(desc)) {
            delete buf;
            return nullptr;
        }
        return buf;
    }

    Image *VulkanDevice::CreateImage(const Image::Descriptor &desc)
    {
        auto *img = new VulkanImage(*this);
        if (!img->Init(desc)) {
            delete img;
            return nullptr;
        }
        return img;
    }

    namespace {
        class VulkanTransientHeap final : public TransientMemoryHeap {
        public:
            VulkanTransientHeap(VulkanDevice &dev, TransientHeapClass cls, VmaAllocation alloc, uint64_t sz, uint64_t align, uint32_t memTypeBit)
                : device(dev), heapClass(cls), allocation(alloc), size(sz), alignment(align), memoryTypeBit(memTypeBit)
            {
            }
            ~VulkanTransientHeap() override
            {
                if (allocation != VK_NULL_HANDLE)
                    vmaFreeMemory(device.GetAllocator(), allocation);
            }
            Device *GetDevice() const noexcept override
            {
                return &device;
            }
            TransientHeapClass GetHeapClass() const noexcept override
            {
                return heapClass;
            }
            uint64_t GetSize() const noexcept override
            {
                return size;
            }
            uint64_t GetAlignment() const noexcept override
            {
                return alignment;
            }
            uint32_t GetMemoryTypeBits() const noexcept override
            {
                return memoryTypeBit;
            }
            VmaAllocation GetAllocation() const noexcept
            {
                return allocation;
            }

        private:
            VulkanDevice      &device;
            TransientHeapClass heapClass;
            VmaAllocation      allocation    = VK_NULL_HANDLE;
            uint64_t           size          = 0;
            uint64_t           alignment     = 0;
            uint32_t           memoryTypeBit = 0;
        };
    } // namespace

    TransientMemoryRequirements VulkanDevice::GetTransientBufferMemoryRequirements(const Buffer::Descriptor &desc) const
    {
        if (!capability.supportsTransientHeapAliasing || desc.memory != MemoryType::GPU_ONLY || !desc.size)
            return {};
        VkBufferCreateInfo bufferCI{};
        bufferCI.sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferCI.size        = desc.size;
        bufferCI.usage       = FromBufferUsageFlags(desc.usage);
        bufferCI.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer temp        = VK_NULL_HANDLE;
        if (deviceFn.vkCreateBuffer(device, &bufferCI, GetVulkanAllocationCallbacks(), &temp) != VK_SUCCESS)
            return {};
        VkMemoryRequirements req{};
        deviceFn.vkGetBufferMemoryRequirements(device, temp, &req);
        deviceFn.vkDestroyBuffer(device, temp, GetVulkanAllocationCallbacks());
        uint32_t deviceLocalMask = 0;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
            if (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                deviceLocalMask |= (1u << i);
        const uint32_t bits = (req.memoryTypeBits & deviceLocalMask) ? (req.memoryTypeBits & deviceLocalMask) : req.memoryTypeBits;
        return {req.size, std::max<uint64_t>(1, req.alignment), bits, req.size != 0 && bits != 0};
    }

    TransientMemoryRequirements VulkanDevice::GetTransientImageMemoryRequirements(const Image::Descriptor &desc) const
    {
        if (!capability.supportsTransientHeapAliasing || desc.memory != MemoryType::GPU_ONLY || desc.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
            return {};
        const VkFormat vkFormat = FromPixelFormat(desc.format);
        if (vkFormat == VK_FORMAT_UNDEFINED)
            return {};
        const VkImageCreateInfo imageCI = BuildVkImageCreateInfo(desc, vkFormat, VK_IMAGE_CREATE_ALIAS_BIT);
        VkImage                 temp    = VK_NULL_HANDLE;
        if (deviceFn.vkCreateImage(device, &imageCI, GetVulkanAllocationCallbacks(), &temp) != VK_SUCCESS)
            return {};
        VkMemoryRequirements req{};
        deviceFn.vkGetImageMemoryRequirements(device, temp, &req);
        deviceFn.vkDestroyImage(device, temp, GetVulkanAllocationCallbacks());
        uint32_t deviceLocalMask = 0;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
            if (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                deviceLocalMask |= (1u << i);
        const uint32_t bits = (req.memoryTypeBits & deviceLocalMask) ? (req.memoryTypeBits & deviceLocalMask) : req.memoryTypeBits;
        return {req.size, std::max<uint64_t>(1, req.alignment), bits, req.size != 0 && bits != 0};
    }

    TransientMemoryHeap *VulkanDevice::CreateTransientHeap(TransientHeapClass heapClass, uint64_t size, uint64_t alignment, uint32_t memoryTypeBits)
    {
        if (!capability.supportsTransientHeapAliasing || !size || !memoryTypeBits)
            return nullptr;
        const uint64_t          align = std::max<uint64_t>(alignment, 64 * 1024);
        VkMemoryRequirements    req{size, align, memoryTypeBits};
        VmaAllocationCreateInfo allocCI{};
        allocCI.flags           = VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT;
        allocCI.usage           = VMA_MEMORY_USAGE_GPU_ONLY;
        allocCI.memoryTypeBits  = memoryTypeBits;
        VmaAllocation     alloc = VK_NULL_HANDLE;
        VmaAllocationInfo info{};
        const VkResult    res = vmaAllocateMemory(allocator, &req, &allocCI, &alloc, &info);
        if (res != VK_SUCCESS || alloc == VK_NULL_HANDLE) {
            LOG_E(TAG, "vmaAllocateMemory for transient heap failed: %d", res);
            return nullptr;
        }
        return new VulkanTransientHeap(*this, heapClass, alloc, size, align, 1u << info.memoryType);
    }

    Buffer *VulkanDevice::CreateAliasingBuffer(TransientMemoryHeap &heap, uint64_t offset, const Buffer::Descriptor &desc)
    {
        if (heap.GetDevice() != this)
            return nullptr;
        auto &vkHeap = static_cast<VulkanTransientHeap &>(heap);
        auto *buf    = new VulkanBuffer(*this);
        if (!buf->InitAliased(heap, vkHeap.GetAllocation(), offset, desc)) {
            delete buf;
            return nullptr;
        }
        return buf;
    }

    Image *VulkanDevice::CreateAliasingImage(TransientMemoryHeap &heap, uint64_t offset, const Image::Descriptor &desc)
    {
        if (heap.GetDevice() != this)
            return nullptr;
        auto &vkHeap = static_cast<VulkanTransientHeap &>(heap);
        auto *img    = new VulkanImage(*this);
        if (!img->InitAliased(heap, vkHeap.GetAllocation(), offset, desc)) {
            delete img;
            return nullptr;
        }
        return img;
    }

    bool VulkanDevice::SetTransientAliasingMode(TransientAliasingMode mode)
    {
        return transientPool && transientPool->SetAliasingMode(mode);
    }

    TransientAliasingMode VulkanDevice::GetTransientAliasingMode() const
    {
        return transientPool ? transientPool->GetAliasingMode() : TransientAliasingMode::OBJECT;
    }

    Sampler *VulkanDevice::CreateSampler(const Sampler::Descriptor &desc)
    {
        auto *smp = new VulkanSampler(*this);
        if (!smp->Init(desc)) {
            delete smp;
            return nullptr;
        }
        return smp;
    }

    std::variant<FrameError, BindlessHandle> VulkanDevice::RegisterBindlessImage(Image *image, BindlessResourceKind kind)
    {
        return bindlessTable ? bindlessTable->RegisterImage(image, kind)
                             : std::variant<FrameError, BindlessHandle>{FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table unavailable"}};
    }

    std::variant<FrameError, BindlessHandle>
    VulkanDevice::RegisterBindlessBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range)
    {
        return bindlessTable ? bindlessTable->RegisterBuffer(buffer, kind, offset, range)
                             : std::variant<FrameError, BindlessHandle>{FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table unavailable"}};
    }

    std::variant<FrameError, BindlessHandle> VulkanDevice::RegisterBindlessSampler(Sampler *sampler)
    {
        return bindlessTable ? bindlessTable->RegisterSampler(sampler)
                             : std::variant<FrameError, BindlessHandle>{FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table unavailable"}};
    }

    FrameOperationResult VulkanDevice::UnregisterBindless(BindlessHandle handle)
    {
        return bindlessTable ? bindlessTable->Unregister(handle)
                             : FrameOperationResult{FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan bindless table unavailable"}};
    }

    SwapChain *VulkanDevice::CreateSwapChain(const SwapChain::Descriptor &desc)
    {
        auto *sc = new VulkanSwapChain(*this);
        if (!sc->Init(desc)) {
            delete sc;
            return nullptr;
        }
        return sc;
    }

    ShaderFunction *VulkanDevice::CreateShaderFunction(const ShaderFunction::Descriptor &desc)
    {
        auto *fn = new VulkanShaderFunction(*this);
        if (!fn->Init(desc)) {
            delete fn;
            return nullptr;
        }
        return fn;
    }

    Shader *VulkanDevice::CreateShader(const Shader::Descriptor &desc)
    {
        auto *shader = new VulkanShader(*this);
        if (!shader->Init(desc)) {
            delete shader;
            return nullptr;
        }
        return shader;
    }

    VkResolveModeFlags VulkanDevice::GetSupportedDepthResolveModes() const
    {
        if (!depthStencilResolveEnabled)
            return 0;
        const auto &instFn = instance.GetInstanceFn();
        if (hasCachedCapabilities && instFn.vkGetPhysicalDeviceProperties2 == cachedProps2Fn)
            return cachedDepthResolveModes;
        VkPhysicalDeviceDepthStencilResolveProperties resolve{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
        VkPhysicalDeviceProperties2                   props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &resolve};
        instFn.vkGetPhysicalDeviceProperties2(gpu, &props2);
        return resolve.supportedDepthResolveModes;
    }

    uint8_t VulkanDevice::GetSupportedDepthResolveModeMask() const noexcept
    {
        if (!depthStencilResolveEnabled)
            return 0u;
        const VkResolveModeFlags vkModes = GetSupportedDepthResolveModes();
        uint8_t                  mask    = 0u;
        if (vkModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT)
            mask |= static_cast<uint8_t>(DepthResolveModeFlagBit::SAMPLE_ZERO);
        if (vkModes & VK_RESOLVE_MODE_MIN_BIT)
            mask |= static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM);
        if (vkModes & VK_RESOLVE_MODE_MAX_BIT)
            mask |= static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM);
        return mask;
    }

    VkResult VulkanDevice::GetImageFormatProperties2D(VkFormat format, VkImageUsageFlags usage, VkImageFormatProperties &out) const
    {
        const auto &instFn = instance.GetInstanceFn();
        if (!hasCachedCapabilities || instFn.vkGetPhysicalDeviceImageFormatProperties != cachedImageFormatPropsFn) {
            return instFn.vkGetPhysicalDeviceImageFormatProperties(gpu, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &out);
        }
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(format)) << 32) | static_cast<uint64_t>(usage);
        {
            std::lock_guard lock(imageFormatCacheMutex);
            if (const auto found = imageFormatCache.find(key); found != imageFormatCache.end()) {
                out = found->second.second;
                return found->second.first;
            }
        }
        VkImageFormatProperties props{};
        const VkResult          status =
            instFn.vkGetPhysicalDeviceImageFormatProperties(gpu, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &props);
        if (status == VK_SUCCESS || status == VK_ERROR_FORMAT_NOT_SUPPORTED) {
            std::lock_guard lock(imageFormatCacheMutex);
            imageFormatCache.emplace(key, std::make_pair(status, props));
        }
        out = props;
        return status;
    }

    PixelFormatFeatureFlags VulkanDevice::GetFormatFeatureFlags(PixelFormat format) const
    {
        const auto index = static_cast<uint32_t>(format);
        if (hasCachedCapabilities && index < static_cast<uint32_t>(PixelFormat::MAX) &&
            instance.GetInstanceFn().vkGetPhysicalDeviceFormatProperties == cachedFormatPropsFn) {
            return cachedFormatFeatures[index];
        }
        VkFormatProperties props = {};
        instance.GetInstanceFn().vkGetPhysicalDeviceFormatProperties(gpu, FromPixelFormat(format), &props);

        const VkFormatFeatureFlags f = props.optimalTilingFeatures;
        PixelFormatFeatureFlags    result;

        if (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
            result |= PixelFormatFeatureFlagBit::COLOR;
        }
        if (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) {
            result |= PixelFormatFeatureFlagBit::BLEND;
        }
        if (f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            result |= PixelFormatFeatureFlagBit::DEPTH_STENCIL;
        }
        if (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
            result |= PixelFormatFeatureFlagBit::SAMPLE;
        }
        if (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) {
            result |= PixelFormatFeatureFlagBit::SAMPLE_FILTER;
        }
        if (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            result |= PixelFormatFeatureFlagBit::STORAGE;
        }
        if (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT) {
            result |= PixelFormatFeatureFlagBit::STORAGE_ATOMIC;
        }

        return result;
    }

} // namespace sky::aurora
