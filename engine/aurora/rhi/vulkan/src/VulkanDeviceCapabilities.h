//
// Created on 2026/10/28.
//

#pragma once

#include <VulkanFunctions.h>
#include <aurora/rhi/VulkanConfig.h>
#include <cstring>
#include <span>
#include <vector>

namespace sky::aurora {
    inline constexpr uint32_t kVulkanDescriptorHeapMinPushDataSize = 256u;

    inline bool HasVulkanDeviceExtension(std::span<const VkExtensionProperties> extensions, const char *name)
    {
        for (const auto &extension : extensions)
            if (std::strcmp(extension.extensionName, name) == 0)
                return true;
        return false;
    }

    inline bool NegotiateVulkanSwapchainMaintenance(PFN_vkGetPhysicalDeviceFeatures2                  query,
                                                    VkPhysicalDevice                                  gpu,
                                                    bool                                              surfaceMaintenance,
                                                    std::span<const VkExtensionProperties>            extensions,
                                                    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT &feature,
                                                    std::vector<const char *>                        &enabled)
    {
        feature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
        if (!query || !surfaceMaintenance || !HasVulkanDeviceExtension(extensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
            return false;
        VkPhysicalDeviceFeatures2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        queried.pNext = &feature;
        query(gpu, &queried);
        if (feature.swapchainMaintenance1 != VK_TRUE)
            return false;
        enabled.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        return true;
    }

    struct VulkanDescriptorHeapCapabilities {
        bool         supported                   = false;
        bool         enabled                     = false;
        VkDeviceSize samplerHeapAlignment        = 0;
        VkDeviceSize resourceHeapAlignment       = 0;
        VkDeviceSize maxSamplerHeapSize          = 0;
        VkDeviceSize maxResourceHeapSize         = 0;
        VkDeviceSize minSamplerHeapReservedRange = 0;
        VkDeviceSize minResourceHeapReservedRange = 0;
        VkDeviceSize samplerDescriptorSize       = 0;
        VkDeviceSize imageDescriptorSize         = 0;
        VkDeviceSize bufferDescriptorSize        = 0;
        VkDeviceSize samplerDescriptorAlignment  = 0;
        VkDeviceSize imageDescriptorAlignment    = 0;
        VkDeviceSize bufferDescriptorAlignment   = 0;
        VkDeviceSize maxPushDataSize             = 0;
    };

    inline bool ValidateVulkanDescriptorHeapProperties(const VulkanDescriptorHeapCapabilities &caps) noexcept
    {
        return caps.maxPushDataSize >= kVulkanDescriptorHeapMinPushDataSize && caps.resourceHeapAlignment > 0 &&
               caps.samplerHeapAlignment > 0 && caps.imageDescriptorSize > 0 && caps.bufferDescriptorSize > 0 &&
               caps.samplerDescriptorSize > 0 && caps.imageDescriptorAlignment > 0 && caps.bufferDescriptorAlignment > 0 &&
               caps.samplerDescriptorAlignment > 0 && caps.maxResourceHeapSize > caps.minResourceHeapReservedRange &&
               caps.maxSamplerHeapSize > caps.minSamplerHeapReservedRange;
    }

    inline bool NegotiateVulkanDescriptorIndexing(PFN_vkGetPhysicalDeviceFeatures2         query,
                                                  VkPhysicalDevice                         gpu,
                                                  uint32_t                                 apiVersion,
                                                  std::span<const VkExtensionProperties>   extensions,
                                                  VkPhysicalDeviceDescriptorIndexingFeatures &feature,
                                                  std::vector<const char *>               &enabled)
    {
        feature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
        if (!query || apiVersion < VK_API_VERSION_1_1)
            return false;
        const bool core12 = apiVersion >= VK_API_VERSION_1_2;
        if (!core12 && (!HasVulkanDeviceExtension(extensions, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) ||
                        !HasVulkanDeviceExtension(extensions, VK_KHR_MAINTENANCE_3_EXTENSION_NAME))) {
            return false;
        }
        VkPhysicalDeviceFeatures2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        queried.pNext = &feature;
        query(gpu, &queried);
        const bool supported = feature.shaderSampledImageArrayNonUniformIndexing == VK_TRUE &&
                               feature.shaderStorageImageArrayNonUniformIndexing == VK_TRUE &&
                               feature.shaderStorageBufferArrayNonUniformIndexing == VK_TRUE &&
                               feature.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE &&
                               feature.descriptorBindingStorageImageUpdateAfterBind == VK_TRUE &&
                               feature.descriptorBindingStorageBufferUpdateAfterBind == VK_TRUE &&
                               feature.descriptorBindingUpdateUnusedWhilePending == VK_TRUE &&
                               feature.descriptorBindingPartiallyBound == VK_TRUE &&
                               feature.runtimeDescriptorArray == VK_TRUE;
        if (!supported) {
            feature = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
            return false;
        }
        // Keep only the required descriptor indexing bits enabled.
        VkPhysicalDeviceDescriptorIndexingFeatures minimal{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES};
        minimal.shaderSampledImageArrayNonUniformIndexing    = VK_TRUE;
        minimal.shaderStorageImageArrayNonUniformIndexing    = VK_TRUE;
        minimal.shaderStorageBufferArrayNonUniformIndexing   = VK_TRUE;
        minimal.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        minimal.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
        minimal.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
        minimal.descriptorBindingUpdateUnusedWhilePending    = VK_TRUE;
        minimal.descriptorBindingPartiallyBound              = VK_TRUE;
        minimal.runtimeDescriptorArray                       = VK_TRUE;
        feature                                              = minimal;
        if (!core12) {
            enabled.push_back(VK_KHR_MAINTENANCE_3_EXTENSION_NAME);
            enabled.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
        }
        return true;
    }

    struct VulkanDeviceNegotiation {
        VkPhysicalDeviceFeatures2                    core{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        VkPhysicalDeviceFeatures                     enabledCore{};
        VkPhysicalDeviceShaderDrawParametersFeatures draw{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
        VkPhysicalDeviceTimelineSemaphoreFeatures    timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
        VkPhysicalDeviceSynchronization2Features     synchronization{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
        VkPhysicalDeviceDynamicRenderingFeatures     rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR localRead{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
#endif
        VkPhysicalDeviceBufferDeviceAddressFeatures bufferDeviceAddress{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        VkPhysicalDeviceDescriptorHeapFeaturesEXT descriptorHeapFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
#endif
        std::vector<const char *>        extensions;
        VulkanDescriptorHeapCapabilities descriptorHeap;
        bool                             renderPass2                = false;
        bool                             dynamicRendering           = false;
        bool                             dynamicRenderingSupported  = false;
        bool                             dynamicRenderingLocalRead  = false;
        bool                             bufferDeviceAddressEnabled = false;
        bool                             storeOpNone                = false;

        VulkanDeviceNegotiation()                                           = default;
        VulkanDeviceNegotiation(const VulkanDeviceNegotiation &)            = delete;
        VulkanDeviceNegotiation &operator=(const VulkanDeviceNegotiation &) = delete;
    };

    inline const char *NegotiateVulkanDevice(PFN_vkGetPhysicalDeviceFeatures2       query,
                                             VkPhysicalDevice                       gpu,
                                             uint32_t                               apiVersion,
                                             std::span<const VkExtensionProperties> extensions,
                                             VulkanDeviceNegotiation               &result,
                                             const VulkanConfig                    &config     = {},
                                             PFN_vkGetPhysicalDeviceProperties2     queryProps = nullptr)
    {
        if (apiVersion < VK_API_VERSION_1_1 || !query)
            return "AuroraVulkan requires Vulkan 1.1 feature queries";
        if (!IsValidVulkanBindingMode(config.bindingMode))
            return "AuroraVulkan received an invalid VulkanBindingMode";
        const bool core12 = apiVersion >= VK_API_VERSION_1_2;
        const bool core13 = apiVersion >= VK_API_VERSION_1_3;
#ifdef VK_API_VERSION_1_4
        const bool core14 = apiVersion >= VK_API_VERSION_1_4;
#else
        const bool core14 = false;
#endif
        const auto has = [&](const char *name) { return HasVulkanDeviceExtension(extensions, name); };
        if (!core12 && !has(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME))
            return "AuroraVulkan requires timeline semaphores (core 1.2 or VK_KHR_timeline_semaphore)";
        if (!core13 && !has(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME))
            return "AuroraVulkan requires synchronization2 (core 1.3 or VK_KHR_synchronization2)";
        result.renderPass2        = core12 || has(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
        const bool depthResolve   = core12 || (result.renderPass2 && has(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME));
        const bool queryRendering = core13 || (depthResolve && has(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        const bool queryLocalRead = queryRendering && (core14 || has(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME));
#else
        const bool queryLocalRead = false;
#endif
        if (!result.renderPass2 && !queryRendering)
            return "AuroraVulkan requires render-pass2 or dynamic rendering";

        bool queryHeap = false;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        const bool wantDescriptorHeap = config.bindingMode != VulkanBindingMode::DESCRIPTOR_SET;
        const bool hasHeapExt         = has(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
        const bool hasBda             = core12 || has(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    #ifdef VK_KHR_MAINTENANCE_5_EXTENSION_NAME
        const bool hasMaint5 = core14 || has(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    #else
        const bool hasMaint5 = core14;
    #endif
        queryHeap = wantDescriptorHeap && hasHeapExt && hasBda && hasMaint5;
#endif
        if (config.bindingMode == VulkanBindingMode::DESCRIPTOR_HEAP && !queryHeap)
            return "Requested Vulkan VK_EXT_descriptor_heap binding mode requires VK_EXT_descriptor_heap, bufferDeviceAddress, and maintenance5";

        result.core.pNext            = &result.draw;
        result.draw.pNext            = &result.timeline;
        result.timeline.pNext        = &result.synchronization;
        void **tailNext              = &result.synchronization.pNext;
        *tailNext                    = nullptr;
        if (queryRendering) {
            *tailNext = &result.rendering;
            tailNext  = &result.rendering.pNext;
            *tailNext = nullptr;
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
            if (queryLocalRead) {
                *tailNext = &result.localRead;
                tailNext  = &result.localRead.pNext;
                *tailNext = nullptr;
            }
#endif
        }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (queryHeap) {
            *tailNext = &result.bufferDeviceAddress;
            tailNext  = &result.bufferDeviceAddress.pNext;
            *tailNext = &result.descriptorHeapFeatures;
            tailNext  = &result.descriptorHeapFeatures.pNext;
            *tailNext = nullptr;
        }
#endif
        query(gpu, &result.core);
        result.enabledCore.samplerAnisotropy         = result.core.features.samplerAnisotropy;
        result.enabledCore.independentBlend          = result.core.features.independentBlend;
        result.enabledCore.multiDrawIndirect         = result.core.features.multiDrawIndirect;
        result.enabledCore.drawIndirectFirstInstance = result.core.features.drawIndirectFirstInstance;
        if (!result.timeline.timelineSemaphore)
            return "Selected GPU does not support timelineSemaphore";
        if (!result.synchronization.synchronization2)
            return "Selected GPU does not support synchronization2";
        result.dynamicRenderingSupported  = queryRendering && result.rendering.dynamicRendering == VK_TRUE;
        result.dynamicRendering           = config.dynamicRendering && result.dynamicRenderingSupported;
        result.rendering.dynamicRendering = result.dynamicRendering ? VK_TRUE : VK_FALSE;
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        result.dynamicRenderingLocalRead =
            result.dynamicRendering && queryLocalRead && result.localRead.dynamicRenderingLocalRead == VK_TRUE;
        result.localRead.dynamicRenderingLocalRead = result.dynamicRenderingLocalRead ? VK_TRUE : VK_FALSE;
#endif
        if (!result.renderPass2 && !result.dynamicRendering)
            return "Selected GPU cannot provide the requested rendering configuration";

#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (queryHeap && result.descriptorHeapFeatures.descriptorHeap == VK_TRUE &&
            result.bufferDeviceAddress.bufferDeviceAddress == VK_TRUE && queryProps != nullptr) {
            VkPhysicalDeviceDescriptorHeapPropertiesEXT heapProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2                 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            props2.pNext = &heapProps;
            queryProps(gpu, &props2);

            VulkanDescriptorHeapCapabilities caps;
            caps.samplerHeapAlignment         = heapProps.samplerHeapAlignment;
            caps.resourceHeapAlignment        = heapProps.resourceHeapAlignment;
            caps.maxSamplerHeapSize           = heapProps.maxSamplerHeapSize;
            caps.maxResourceHeapSize          = heapProps.maxResourceHeapSize;
            caps.minSamplerHeapReservedRange  = heapProps.minSamplerHeapReservedRange;
            caps.minResourceHeapReservedRange = heapProps.minResourceHeapReservedRange;
            caps.samplerDescriptorSize        = heapProps.samplerDescriptorSize;
            caps.imageDescriptorSize          = heapProps.imageDescriptorSize;
            caps.bufferDescriptorSize         = heapProps.bufferDescriptorSize;
            caps.samplerDescriptorAlignment   = heapProps.samplerDescriptorAlignment;
            caps.imageDescriptorAlignment     = heapProps.imageDescriptorAlignment;
            caps.bufferDescriptorAlignment    = heapProps.bufferDescriptorAlignment;
            caps.maxPushDataSize              = heapProps.maxPushDataSize;

            if (ValidateVulkanDescriptorHeapProperties(caps)) {
                caps.supported                         = true;
                caps.enabled                           = true;
                result.descriptorHeap                  = caps;
                result.bufferDeviceAddressEnabled      = true;
                result.descriptorHeapFeatures.descriptorHeapCaptureReplay = VK_FALSE;
                result.bufferDeviceAddress.bufferDeviceAddressCaptureReplay = VK_FALSE;
                result.bufferDeviceAddress.bufferDeviceAddressMultiDevice   = VK_FALSE;
            }
        }
#endif
        if (config.bindingMode == VulkanBindingMode::DESCRIPTOR_HEAP && !result.descriptorHeap.enabled)
            return "Requested Vulkan VK_EXT_descriptor_heap binding mode is unsupported or lacks 256B push data";

        if (!core12) {
            result.extensions.push_back(VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            if (result.renderPass2)
                result.extensions.push_back(VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
            if (depthResolve)
                result.extensions.push_back(VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
            if (result.bufferDeviceAddressEnabled)
                result.extensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
        }
        if (!core13) {
            result.extensions.push_back(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
            if (result.dynamicRendering)
                result.extensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        }
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        if (result.dynamicRenderingLocalRead && !core14)
            result.extensions.push_back(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
#endif
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (result.descriptorHeap.enabled) {
    #ifdef VK_KHR_MAINTENANCE_5_EXTENSION_NAME
            if (!core14)
                result.extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    #endif
            result.extensions.push_back(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
        }
#endif
        // VK_ATTACHMENT_STORE_OP_NONE is core in Vulkan 1.3 and provided by dynamic_rendering or load_store_op_none.
        result.storeOpNone = core13 || result.dynamicRendering;
        if (!result.storeOpNone) {
#ifdef VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME
            if (has(VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME)) {
                result.extensions.push_back(VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
                result.storeOpNone = true;
            } else
#endif
                if (has(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME)) {
                result.extensions.push_back(VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
                result.storeOpNone = true;
            }
        }
        // Unsupported optional feature structures must not enter the device enable chain.
        tailNext  = &result.synchronization.pNext;
        *tailNext = nullptr;
        if (result.dynamicRendering) {
            *tailNext = &result.rendering;
            tailNext  = &result.rendering.pNext;
            *tailNext = nullptr;
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
            if (result.dynamicRenderingLocalRead) {
                *tailNext = &result.localRead;
                tailNext  = &result.localRead.pNext;
                *tailNext = nullptr;
            }
#endif
        }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (result.descriptorHeap.enabled) {
            *tailNext = &result.bufferDeviceAddress;
            tailNext  = &result.bufferDeviceAddress.pNext;
            *tailNext = &result.descriptorHeapFeatures;
            tailNext  = &result.descriptorHeapFeatures.pNext;
            *tailNext = nullptr;
        }
#endif
        return nullptr;
    }

    inline void AppendVulkanDeviceFeature(VulkanDeviceNegotiation &negotiated, void *featureStruct) noexcept
    {
        if (!featureStruct)
            return;
        auto *node = reinterpret_cast<VkBaseOutStructure *>(&negotiated.synchronization);
        while (node->pNext) {
            node = node->pNext;
        }
        node->pNext = static_cast<VkBaseOutStructure *>(featureStruct);
    }

    inline void LoadVulkanPromotedFunctions(PFN_vkGetDeviceProcAddr query,
                                            VkDevice                device,
                                            uint32_t                apiVersion,
                                            bool                    dynamicRendering,
                                            bool                    renderPass2,
                                            VulkanDeviceFunctions  &fn,
                                            bool                    dynamicRenderingLocalRead = false)
    {
#define LOAD_PROMOTED(name, version) fn.name = reinterpret_cast<PFN_##name>(query(device, apiVersion >= version ? #name : #name "KHR"))
        LOAD_PROMOTED(vkGetSemaphoreCounterValue, VK_API_VERSION_1_2);
        LOAD_PROMOTED(vkWaitSemaphores, VK_API_VERSION_1_2);
        LOAD_PROMOTED(vkSignalSemaphore, VK_API_VERSION_1_2);
        LOAD_PROMOTED(vkQueueSubmit2, VK_API_VERSION_1_3);
        LOAD_PROMOTED(vkCmdPipelineBarrier2, VK_API_VERSION_1_3);
        if (dynamicRendering) {
            LOAD_PROMOTED(vkCmdBeginRendering, VK_API_VERSION_1_3);
            LOAD_PROMOTED(vkCmdEndRendering, VK_API_VERSION_1_3);
        } else {
            fn.vkCmdBeginRendering = nullptr;
            fn.vkCmdEndRendering   = nullptr;
        }
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
        if (dynamicRendering && dynamicRenderingLocalRead) {
#ifdef VK_API_VERSION_1_4
            const bool core14 = apiVersion >= VK_API_VERSION_1_4;
#else
            const bool core14 = false;
#endif
            fn.vkCmdSetRenderingAttachmentLocations = reinterpret_cast<PFN_vkCmdSetRenderingAttachmentLocationsKHR>(
                query(device, core14 ? "vkCmdSetRenderingAttachmentLocations" : "vkCmdSetRenderingAttachmentLocationsKHR"));
            fn.vkCmdSetRenderingInputAttachmentIndices = reinterpret_cast<PFN_vkCmdSetRenderingInputAttachmentIndicesKHR>(
                query(device, core14 ? "vkCmdSetRenderingInputAttachmentIndices" : "vkCmdSetRenderingInputAttachmentIndicesKHR"));
        } else {
            fn.vkCmdSetRenderingAttachmentLocations    = nullptr;
            fn.vkCmdSetRenderingInputAttachmentIndices = nullptr;
        }
#else
        (void)dynamicRenderingLocalRead;
#endif
        if (renderPass2) {
            LOAD_PROMOTED(vkCreateRenderPass2, VK_API_VERSION_1_2);
            LOAD_PROMOTED(vkCmdBeginRenderPass2, VK_API_VERSION_1_2);
            LOAD_PROMOTED(vkCmdNextSubpass2, VK_API_VERSION_1_2);
            LOAD_PROMOTED(vkCmdEndRenderPass2, VK_API_VERSION_1_2);
        } else {
            fn.vkCreateRenderPass2   = nullptr;
            fn.vkCmdBeginRenderPass2 = nullptr;
            fn.vkCmdNextSubpass2     = nullptr;
            fn.vkCmdEndRenderPass2   = nullptr;
        }
#undef LOAD_PROMOTED
    }

    inline void LoadVulkanDescriptorHeapFunctions(PFN_vkGetDeviceProcAddr query,
                                                  VkDevice                device,
                                                  uint32_t                apiVersion,
                                                  bool                    bufferDeviceAddress,
                                                  bool                    descriptorHeap,
                                                  VulkanDeviceFunctions  &fn)
    {
        if (bufferDeviceAddress) {
            fn.vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(
                query(device, apiVersion >= VK_API_VERSION_1_2 ? "vkGetBufferDeviceAddress" : "vkGetBufferDeviceAddressKHR"));
        } else {
            fn.vkGetBufferDeviceAddress = nullptr;
        }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        if (descriptorHeap) {
            fn.vkWriteResourceDescriptorsEXT = reinterpret_cast<PFN_vkWriteResourceDescriptorsEXT>(query(device, "vkWriteResourceDescriptorsEXT"));
            fn.vkWriteSamplerDescriptorsEXT  = reinterpret_cast<PFN_vkWriteSamplerDescriptorsEXT>(query(device, "vkWriteSamplerDescriptorsEXT"));
            fn.vkCmdBindResourceHeapEXT      = reinterpret_cast<PFN_vkCmdBindResourceHeapEXT>(query(device, "vkCmdBindResourceHeapEXT"));
            fn.vkCmdBindSamplerHeapEXT       = reinterpret_cast<PFN_vkCmdBindSamplerHeapEXT>(query(device, "vkCmdBindSamplerHeapEXT"));
            fn.vkCmdPushDataEXT              = reinterpret_cast<PFN_vkCmdPushDataEXT>(query(device, "vkCmdPushDataEXT"));
        } else {
            fn.vkWriteResourceDescriptorsEXT = nullptr;
            fn.vkWriteSamplerDescriptorsEXT  = nullptr;
            fn.vkCmdBindResourceHeapEXT      = nullptr;
            fn.vkCmdBindSamplerHeapEXT       = nullptr;
            fn.vkCmdPushDataEXT              = nullptr;
        }
#else
        (void)descriptorHeap;
#endif
    }

    inline bool HasVulkanDescriptorHeapFunctions(const VulkanDeviceFunctions &fn) noexcept
    {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        return fn.vkGetBufferDeviceAddress && fn.vkWriteResourceDescriptorsEXT && fn.vkWriteSamplerDescriptorsEXT &&
               fn.vkCmdBindResourceHeapEXT && fn.vkCmdBindSamplerHeapEXT && fn.vkCmdPushDataEXT;
#else
        (void)fn;
        return false;
#endif
    }

    inline bool HasVulkanRequiredFunctions(const VulkanDeviceFunctions &fn, bool dynamicRendering, bool renderPass2)
    {
        return fn.vkGetSemaphoreCounterValue && fn.vkWaitSemaphores && fn.vkSignalSemaphore && fn.vkQueueSubmit2 && fn.vkCmdPipelineBarrier2 &&
               (!dynamicRendering || (fn.vkCmdBeginRendering && fn.vkCmdEndRendering)) &&
               (!renderPass2 || (fn.vkCreateRenderPass2 && fn.vkCmdBeginRenderPass2 && fn.vkCmdNextSubpass2 && fn.vkCmdEndRenderPass2));
    }

} // namespace sky::aurora
