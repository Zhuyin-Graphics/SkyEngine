//
// Created on 2026/10/28.
//

#include <core/platform/Platform.h>

#if !SKY_PLATFORM_IOS
    #include "VulkanDeviceCapabilities.h"
    #include "rdg/VulkanDescriptorHeapLayout.h"
    #include <algorithm>
    #include <gtest/gtest.h>
    #include <set>
    #include <string>

using namespace sky::aurora;

namespace {
    struct FeatureProbe {
        bool                         timeline        = true;
        bool                         synchronization = true;
        bool                         rendering       = true;
        bool                         localRead       = true;
        bool                         maintenance     = true;
        bool                         multiDrawIndirect     = true;
        bool                         firstInstanceIndirect = true;
        bool                         bufferDeviceAddress   = true;
        bool                         descriptorHeap        = true;
        bool                         descriptorIndexing    = true;
        uint32_t                     calls           = 0;
        std::vector<VkStructureType> structures;
    };
    struct PropertyProbe {
        VkDeviceSize samplerHeapAlignment         = 256;
        VkDeviceSize resourceHeapAlignment        = 256;
        VkDeviceSize maxSamplerHeapSize           = 64 * 1024;
        VkDeviceSize maxResourceHeapSize          = 64 * 1024 * 1024;
        VkDeviceSize minSamplerHeapReservedRange  = 1024;
        VkDeviceSize minResourceHeapReservedRange = 4096;
        VkDeviceSize samplerDescriptorSize        = 32;
        VkDeviceSize imageDescriptorSize          = 64;
        VkDeviceSize bufferDescriptorSize         = 32;
        VkDeviceSize samplerDescriptorAlignment   = 32;
        VkDeviceSize imageDescriptorAlignment     = 64;
        VkDeviceSize bufferDescriptorAlignment    = 16;
        VkDeviceSize maxPushDataSize              = 256;
        uint32_t     calls                        = 0;
    };
    struct FunctionProbe {
        std::vector<std::string> requested;
        std::set<std::string>    missing;
    };
    thread_local FeatureProbe  *features   = nullptr;
    thread_local PropertyProbe *properties = nullptr;
    thread_local FunctionProbe *functions  = nullptr;

    void VKAPI_CALL QueryFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *value)
    {
        ++features->calls;
        value->features.samplerAnisotropy = VK_TRUE;
        value->features.multiDrawIndirect         = features->multiDrawIndirect;
        value->features.drawIndirectFirstInstance = features->firstInstanceIndirect;
        value->features.geometryShader            = VK_TRUE;
        for (auto *entry = static_cast<VkBaseOutStructure *>(value->pNext); entry; entry = entry->pNext) {
            features->structures.push_back(entry->sType);
            switch (entry->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES:
                static_cast<VkPhysicalDeviceShaderDrawParametersFeatures *>(static_cast<void *>(entry))->shaderDrawParameters = VK_TRUE;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES:
                static_cast<VkPhysicalDeviceTimelineSemaphoreFeatures *>(static_cast<void *>(entry))->timelineSemaphore = features->timeline;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
                static_cast<VkPhysicalDeviceSynchronization2Features *>(static_cast<void *>(entry))->synchronization2 = features->synchronization;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES:
                static_cast<VkPhysicalDeviceDynamicRenderingFeatures *>(static_cast<void *>(entry))->dynamicRendering = features->rendering;
                break;
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR:
                static_cast<VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR *>(static_cast<void *>(entry))->dynamicRenderingLocalRead =
                    features->localRead;
                break;
#endif
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT:
                static_cast<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT *>(static_cast<void *>(entry))->swapchainMaintenance1 =
                    features->maintenance;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
                static_cast<VkPhysicalDeviceBufferDeviceAddressFeatures *>(static_cast<void *>(entry))->bufferDeviceAddress =
                    features->bufferDeviceAddress;
                break;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT:
                static_cast<VkPhysicalDeviceDescriptorHeapFeaturesEXT *>(static_cast<void *>(entry))->descriptorHeap = features->descriptorHeap;
                break;
#endif
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: {
                auto *idx                                            = static_cast<VkPhysicalDeviceDescriptorIndexingFeatures *>(static_cast<void *>(entry));
                const VkBool32 enabled                               = features->descriptorIndexing ? VK_TRUE : VK_FALSE;
                idx->shaderSampledImageArrayNonUniformIndexing       = enabled;
                idx->shaderStorageImageArrayNonUniformIndexing       = enabled;
                idx->shaderStorageBufferArrayNonUniformIndexing      = enabled;
                idx->descriptorBindingSampledImageUpdateAfterBind    = enabled;
                idx->descriptorBindingStorageImageUpdateAfterBind    = enabled;
                idx->descriptorBindingStorageBufferUpdateAfterBind   = enabled;
                idx->descriptorBindingUpdateUnusedWhilePending       = enabled;
                idx->descriptorBindingPartiallyBound                 = enabled;
                idx->runtimeDescriptorArray                          = enabled;
                break;
            }
            default: ADD_FAILURE() << "Unexpected feature structure " << entry->sType; break;
            }
        }
    }
    [[maybe_unused]] void VKAPI_CALL QueryProperties(VkPhysicalDevice, VkPhysicalDeviceProperties2 *value)
    {
        ++properties->calls;
        for (auto *entry = static_cast<VkBaseOutStructure *>(value->pNext); entry; entry = entry->pNext) {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            if (entry->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT) {
                auto *hp                         = static_cast<VkPhysicalDeviceDescriptorHeapPropertiesEXT *>(static_cast<void *>(entry));
                hp->samplerHeapAlignment         = properties->samplerHeapAlignment;
                hp->resourceHeapAlignment        = properties->resourceHeapAlignment;
                hp->maxSamplerHeapSize           = properties->maxSamplerHeapSize;
                hp->maxResourceHeapSize          = properties->maxResourceHeapSize;
                hp->minSamplerHeapReservedRange  = properties->minSamplerHeapReservedRange;
                hp->minResourceHeapReservedRange = properties->minResourceHeapReservedRange;
                hp->samplerDescriptorSize        = properties->samplerDescriptorSize;
                hp->imageDescriptorSize          = properties->imageDescriptorSize;
                hp->bufferDescriptorSize         = properties->bufferDescriptorSize;
                hp->samplerDescriptorAlignment   = properties->samplerDescriptorAlignment;
                hp->imageDescriptorAlignment     = properties->imageDescriptorAlignment;
                hp->bufferDescriptorAlignment    = properties->bufferDescriptorAlignment;
                hp->maxPushDataSize              = properties->maxPushDataSize;
                continue;
            }
#endif
            ADD_FAILURE() << "Unexpected property structure " << entry->sType;
        }
    }
    void VKAPI_CALL NativeEntry()
    {
    }
    PFN_vkVoidFunction VKAPI_CALL QueryFunction(VkDevice, const char *name)
    {
        functions->requested.emplace_back(name);
        return functions->missing.contains(name) ? nullptr : NativeEntry;
    }
    std::vector<VkExtensionProperties> Extensions(std::initializer_list<const char *> names)
    {
        std::vector<VkExtensionProperties> result;
        for (const auto *name : names) {
            VkExtensionProperties value{};
            std::strncpy(value.extensionName, name, sizeof(value.extensionName) - 1);
            result.push_back(value);
        }
        return result;
    }
    std::set<std::string> EnabledExtensions(const VulkanDeviceNegotiation &value)
    {
        return {value.extensions.begin(), value.extensions.end()};
    }
    class VulkanDeviceCapabilityTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            features   = &featureProbe;
            properties = &propertyProbe;
            functions  = &functionProbe;
        }
        void TearDown() override
        {
            features   = nullptr;
            properties = nullptr;
            functions  = nullptr;
        }
        FeatureProbe  featureProbe;
        PropertyProbe propertyProbe;
        FunctionProbe functionProbe;
    };
} // namespace

TEST_F(VulkanDeviceCapabilityTest, MissingOptionalMaintenanceDoesNotQueryOrEnableIt)
{
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT feature{};
    std::vector<const char *>                        enabled{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    const auto                                       advertised = Extensions({VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME});
    EXPECT_FALSE(NegotiateVulkanSwapchainMaintenance(QueryFeatures, VK_NULL_HANDLE, true, {}, feature, enabled));
    EXPECT_FALSE(NegotiateVulkanSwapchainMaintenance(QueryFeatures, VK_NULL_HANDLE, false, advertised, feature, enabled));
    EXPECT_FALSE(NegotiateVulkanSwapchainMaintenance(nullptr, VK_NULL_HANDLE, true, advertised, feature, enabled));
    EXPECT_EQ(featureProbe.calls, 0U);
    EXPECT_EQ(enabled.size(), 1U);
    EXPECT_EQ(feature.swapchainMaintenance1, VK_FALSE);
}

TEST_F(VulkanDeviceCapabilityTest, MaintenanceRequiresBothExtensionAndFeature)
{
    const auto                                       advertised = Extensions({VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME});
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT feature{};
    std::vector<const char *>                        enabled;
    featureProbe.maintenance = false;
    EXPECT_FALSE(NegotiateVulkanSwapchainMaintenance(QueryFeatures, VK_NULL_HANDLE, true, advertised, feature, enabled));
    EXPECT_TRUE(enabled.empty());
    featureProbe.maintenance = true;
    EXPECT_TRUE(NegotiateVulkanSwapchainMaintenance(QueryFeatures, VK_NULL_HANDLE, true, advertised, feature, enabled));
    ASSERT_EQ(enabled.size(), 1U);
    EXPECT_STREQ(enabled.front(), VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
    EXPECT_EQ(featureProbe.calls, 2U);
    EXPECT_EQ(feature.swapchainMaintenance1, VK_TRUE);
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan11QueriesAdvertisedKHRFeaturesAndUsesTheRenderPassCompiler)
{
    const auto              extensions = Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                                                     VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
    EXPECT_FALSE(negotiated.dynamicRendering);
    EXPECT_TRUE(negotiated.renderPass2);
    EXPECT_EQ(negotiated.draw.shaderDrawParameters, VK_TRUE);
    EXPECT_EQ(negotiated.core.features.samplerAnisotropy, VK_TRUE);
    EXPECT_EQ(featureProbe.structures, (std::vector<VkStructureType>{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES,
                                                                     VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
                                                                     VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES}));
    EXPECT_EQ(EnabledExtensions(negotiated),
              (std::set<std::string>{VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                                     VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME}));
    EXPECT_EQ(negotiated.synchronization.pNext, nullptr);
}

TEST_F(VulkanDeviceCapabilityTest, Core13DoesNotRequirePromotedExtensionNames)
{
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, negotiated), nullptr);
    EXPECT_TRUE(negotiated.dynamicRendering);
    EXPECT_TRUE(negotiated.renderPass2);
    EXPECT_TRUE(negotiated.extensions.empty());
    EXPECT_EQ(featureProbe.structures.size(), 4U);
    EXPECT_EQ(featureProbe.structures.back(), VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
}

TEST_F(VulkanDeviceCapabilityTest, EnablesOnlySupportedIndirectCoreFeatures)
{
    for (const bool multiDraw : {false, true}) {
        for (const bool firstInstance : {false, true}) {
            featureProbe.multiDrawIndirect     = multiDraw;
            featureProbe.firstInstanceIndirect = firstInstance;
            VulkanDeviceNegotiation negotiated;
            ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, negotiated), nullptr);
            EXPECT_EQ(negotiated.enabledCore.multiDrawIndirect, multiDraw ? VK_TRUE : VK_FALSE);
            EXPECT_EQ(negotiated.enabledCore.drawIndirectFirstInstance, firstInstance ? VK_TRUE : VK_FALSE);
            EXPECT_EQ(negotiated.enabledCore.samplerAnisotropy, VK_TRUE);
            EXPECT_EQ(negotiated.enabledCore.geometryShader, VK_FALSE);
        }
    }
}

TEST_F(VulkanDeviceCapabilityTest, Core12UsesItsCoreTimelineAndRenderPassWithKHRSyncAndRendering)
{
    const auto              extensions = Extensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, extensions, negotiated), nullptr);
    EXPECT_TRUE(negotiated.dynamicRendering);
    EXPECT_EQ(EnabledExtensions(negotiated),
              (std::set<std::string>{VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME}));
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan11DynamicRenderingEnablesItsAdvertisedDependencies)
{
    const auto extensions =
        Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
                    VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
    EXPECT_TRUE(negotiated.dynamicRendering);
    EXPECT_EQ(EnabledExtensions(negotiated).size(), extensions.size());
    EXPECT_EQ(negotiated.synchronization.pNext, &negotiated.rendering);
}

TEST_F(VulkanDeviceCapabilityTest, MissingDynamicDependencyKeepsOnlyTheAvailableRenderPassPath)
{
    const auto              extensions = Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                                                     VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
    EXPECT_FALSE(negotiated.dynamicRendering);
    EXPECT_EQ(featureProbe.structures.size(), 3U);
    EXPECT_FALSE(EnabledExtensions(negotiated).contains(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
}

TEST_F(VulkanDeviceCapabilityTest, AdvertisedButFalseDynamicFeatureIsNotEnabled)
{
    featureProbe.rendering             = false;
    const auto              extensions = Extensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, extensions, negotiated), nullptr);
    EXPECT_FALSE(negotiated.dynamicRendering);
    EXPECT_EQ(featureProbe.structures.size(), 4U);
    EXPECT_EQ(negotiated.synchronization.pNext, nullptr);
    EXPECT_EQ(EnabledExtensions(negotiated), (std::set<std::string>{VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME}));
}

TEST_F(VulkanDeviceCapabilityTest, MissingRequiredExtensionFailsBeforeAnyFeatureQuery)
{
    for (const auto *missing :
         {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME}) {
        auto extensions = Extensions(
            {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
        std::erase_if(extensions, [&](const auto &extension) { return std::strcmp(extension.extensionName, missing) == 0; });
        VulkanDeviceNegotiation negotiated;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
    }
    EXPECT_EQ(featureProbe.calls, 0U);
}

TEST_F(VulkanDeviceCapabilityTest, RequiredFeaturesCannotBeInventedFromExtensionNames)
{
    const auto extensions =
        Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
    for (const bool missingTimeline : {false, true}) {
        featureProbe.timeline        = !missingTimeline;
        featureProbe.synchronization = missingTimeline;
        VulkanDeviceNegotiation negotiated;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
        EXPECT_TRUE(negotiated.extensions.empty());
    }
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan10OrMissingFeatureQueryIsRejected)
{
    VulkanDeviceNegotiation oldDevice, missingQuery;
    EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_0, {}, oldDevice), nullptr);
    EXPECT_NE(NegotiateVulkanDevice(nullptr, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, missingQuery), nullptr);
    EXPECT_EQ(featureProbe.calls, 0U);
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan11UsesKHRCommandsEvenWhenCoreTrampolinesExist)
{
    VulkanDeviceFunctions fn;
    fn.vkCmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(NativeEntry);
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_1, false, true, fn);
    ASSERT_EQ(functionProbe.requested.size(), 9U);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, false, true));
    EXPECT_EQ(fn.vkCmdBeginRendering, nullptr);
    EXPECT_EQ(fn.vkCmdEndRendering, nullptr);
    for (const auto &name : functionProbe.requested)
        EXPECT_TRUE(name.ends_with("KHR")) << name;
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkQueueSubmit2KHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkGetSemaphoreCounterValueKHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCreateRenderPass2KHR"), 1);
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan13UsesCoreCommandsWithoutRequiringKHRExports)
{
    VulkanDeviceFunctions fn;
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, true, fn);
    ASSERT_EQ(functionProbe.requested.size(), 11U);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, true, true));
    for (const auto &name : functionProbe.requested)
        EXPECT_FALSE(name.ends_with("KHR")) << name;
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan12LoadsTheCorrectMixedCommandFamilies)
{
    VulkanDeviceFunctions fn;
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_2, true, true, fn);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, true, true));
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkGetSemaphoreCounterValue"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCreateRenderPass2"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkQueueSubmit2KHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCmdBeginRenderingKHR"), 1);
}

TEST_F(VulkanDeviceCapabilityTest, AnEnabledFeatureWithAMissingRequiredCommandIsRejected)
{
    for (const auto *missing : {"vkQueueSubmit2KHR", "vkCmdPipelineBarrier2KHR", "vkGetSemaphoreCounterValueKHR", "vkWaitSemaphoresKHR",
                                "vkSignalSemaphoreKHR", "vkCreateRenderPass2KHR", "vkCmdBeginRenderPass2KHR", "vkCmdNextSubpass2KHR",
                                "vkCmdEndRenderPass2KHR", "vkCmdBeginRenderingKHR", "vkCmdEndRenderingKHR"}) {
        functionProbe.missing = {missing};
        VulkanDeviceFunctions fn;
        LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_1, true, true, fn);
        EXPECT_FALSE(HasVulkanRequiredFunctions(fn, true, true)) << missing;
    }
}

TEST_F(VulkanDeviceCapabilityTest, DisabledDynamicPreferenceKeepsSupportButDoesNotEnableItsFeatureOrExtension)
{
    const auto              extensions = Extensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
    VulkanDeviceNegotiation negotiated;
    ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, extensions, negotiated, {false}), nullptr);
    EXPECT_TRUE(negotiated.dynamicRenderingSupported);
    EXPECT_FALSE(negotiated.dynamicRendering);
    EXPECT_EQ(negotiated.rendering.dynamicRendering, VK_FALSE);
    EXPECT_EQ(negotiated.synchronization.pNext, nullptr);
    EXPECT_FALSE(EnabledExtensions(negotiated).contains(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME));
    EXPECT_TRUE(negotiated.renderPass2);
    EXPECT_FALSE(negotiated.storeOpNone);
}

TEST_F(VulkanDeviceCapabilityTest, StoreOpNoneUsesCore13DynamicRenderingOrExtension)
{
    {
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, negotiated), nullptr);
        EXPECT_TRUE(negotiated.storeOpNone);
        EXPECT_TRUE(negotiated.extensions.empty());
    }
    {
        const auto              extensions = Extensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, extensions, negotiated), nullptr);
        EXPECT_TRUE(negotiated.dynamicRendering);
        EXPECT_TRUE(negotiated.storeOpNone);
        EXPECT_EQ(EnabledExtensions(negotiated),
                  (std::set<std::string>{VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME}));
    }
    {
        const auto              extensions = Extensions({VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, extensions, negotiated), nullptr);
        EXPECT_FALSE(negotiated.dynamicRendering);
        EXPECT_TRUE(negotiated.storeOpNone);
        EXPECT_EQ(EnabledExtensions(negotiated),
                  (std::set<std::string>{VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME}));
    }
}

#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
TEST_F(VulkanDeviceCapabilityTest, DynamicRenderingLocalReadNegotiatesExtensionAndLoadsCommands)
{
    {
        const auto              extensions = Extensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, extensions, negotiated), nullptr);
        EXPECT_TRUE(negotiated.dynamicRendering);
        EXPECT_TRUE(negotiated.dynamicRenderingLocalRead);
        EXPECT_EQ(negotiated.rendering.pNext, &negotiated.localRead);
        EXPECT_EQ(EnabledExtensions(negotiated), (std::set<std::string>{VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME}));

        VulkanDeviceFunctions fn;
        LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, true, fn, true);
        EXPECT_NE(fn.vkCmdSetRenderingAttachmentLocations, nullptr);
        EXPECT_NE(fn.vkCmdSetRenderingInputAttachmentIndices, nullptr);
        EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCmdSetRenderingAttachmentLocationsKHR"), 1);
        EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCmdSetRenderingInputAttachmentIndicesKHR"), 1);
    }
    {
        featureProbe.localRead             = false;
        const auto              extensions = Extensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, extensions, negotiated), nullptr);
        EXPECT_TRUE(negotiated.dynamicRendering);
        EXPECT_FALSE(negotiated.dynamicRenderingLocalRead);
        EXPECT_EQ(negotiated.rendering.pNext, nullptr);
        EXPECT_TRUE(negotiated.extensions.empty());
    }
    {
        featureProbe.localRead             = true;
        const auto              extensions = Extensions({VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, extensions, negotiated, {false}), nullptr);
        EXPECT_FALSE(negotiated.dynamicRendering);
        EXPECT_FALSE(negotiated.dynamicRenderingLocalRead);
        EXPECT_EQ(negotiated.synchronization.pNext, nullptr);
        EXPECT_TRUE(negotiated.extensions.empty());
    }
}
#endif

#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
TEST_F(VulkanDeviceCapabilityTest, DescriptorHeapNegotiationRespectsBindingModeAnd256BPushDataGate)
{
    const auto fullExts = Extensions({VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME});

    // Invalid binding mode fails before querying the driver.
    {
        VulkanConfig            badCfg;
        badCfg.bindingMode = VulkanBindingMode::END;
        VulkanDeviceNegotiation negotiated;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, fullExts, negotiated, badCfg, QueryProperties), nullptr);
        EXPECT_EQ(featureProbe.calls, 0u);
    }

    // Explicit DESCRIPTOR_SET never queries or enables VK_EXT_descriptor_heap.
    {
        VulkanConfig            setCfg;
        setCfg.bindingMode = VulkanBindingMode::DESCRIPTOR_SET;
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, fullExts, negotiated, setCfg, QueryProperties), nullptr);
        EXPECT_FALSE(negotiated.descriptorHeap.enabled);
        EXPECT_FALSE(EnabledExtensions(negotiated).contains(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME));
        EXPECT_EQ(propertyProbe.calls, 0u);
    }

    // Explicit DESCRIPTOR_HEAP fails closed when extension or maintenance5 is missing.
    {
        VulkanConfig            heapCfg;
        heapCfg.bindingMode = VulkanBindingMode::DESCRIPTOR_HEAP;
        VulkanDeviceNegotiation negotiated;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, Extensions({VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME}),
                                        negotiated, heapCfg, QueryProperties),
                  nullptr);
    }

    // maxPushDataSize < 256 falls back under AUTO and fails closed under DESCRIPTOR_HEAP.
    {
        propertyProbe.maxPushDataSize = 128;
        VulkanConfig autoCfg;
        autoCfg.bindingMode = VulkanBindingMode::AUTO;
        VulkanDeviceNegotiation autoNeg;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, fullExts, autoNeg, autoCfg, QueryProperties), nullptr);
        EXPECT_FALSE(autoNeg.descriptorHeap.enabled);
        EXPECT_FALSE(EnabledExtensions(autoNeg).contains(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME));

        VulkanConfig heapCfg;
        heapCfg.bindingMode = VulkanBindingMode::DESCRIPTOR_HEAP;
        VulkanDeviceNegotiation heapNeg;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, fullExts, heapNeg, heapCfg, QueryProperties), nullptr);
        propertyProbe.maxPushDataSize = 256;
    }

    // Valid properties enable VK_EXT_descriptor_heap, maintenance5, and BDA cleanly under AUTO and DESCRIPTOR_HEAP.
    for (const auto mode : {VulkanBindingMode::AUTO, VulkanBindingMode::DESCRIPTOR_HEAP}) {
        VulkanConfig cfg;
        cfg.bindingMode = mode;
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, fullExts, negotiated, cfg, QueryProperties), nullptr);
        EXPECT_TRUE(negotiated.descriptorHeap.enabled);
        EXPECT_TRUE(negotiated.bufferDeviceAddressEnabled);
        EXPECT_EQ(negotiated.descriptorHeap.maxPushDataSize, 256u);
        const auto enabled = EnabledExtensions(negotiated);
        EXPECT_TRUE(enabled.contains(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME));
        EXPECT_TRUE(enabled.contains(VK_KHR_MAINTENANCE_5_EXTENSION_NAME));
    }
}

TEST_F(VulkanDeviceCapabilityTest, DescriptorHeapFunctionLoadingAndDescriptorIndexingNegotiation)
{
    VulkanDeviceFunctions fn;
    LoadVulkanDescriptorHeapFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, true, fn);
    EXPECT_TRUE(HasVulkanDescriptorHeapFunctions(fn));

    for (const auto *missing : {"vkGetBufferDeviceAddress", "vkWriteResourceDescriptorsEXT", "vkWriteSamplerDescriptorsEXT",
                                "vkCmdBindResourceHeapEXT", "vkCmdBindSamplerHeapEXT", "vkCmdPushDataEXT"}) {
        functionProbe.missing = {missing};
        VulkanDeviceFunctions partial;
        LoadVulkanDescriptorHeapFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, true, partial);
        EXPECT_FALSE(HasVulkanDescriptorHeapFunctions(partial)) << missing;
    }
    functionProbe.missing.clear();

    // Descriptor indexing succeeds on Vulkan 1.2+ without extra extensions, and on Vulkan 1.1 with KHR/EXT extensions.
    {
        VkPhysicalDeviceDescriptorIndexingFeatures feat{};
        std::vector<const char *>                  enabled;
        EXPECT_TRUE(NegotiateVulkanDescriptorIndexing(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, {}, feat, enabled));
        EXPECT_TRUE(enabled.empty());
        EXPECT_EQ(feat.descriptorBindingPartiallyBound, VK_TRUE);
    }
    {
        const auto                                 exts = Extensions({VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, VK_KHR_MAINTENANCE_3_EXTENSION_NAME});
        VkPhysicalDeviceDescriptorIndexingFeatures feat{};
        std::vector<const char *>                  enabled;
        EXPECT_TRUE(NegotiateVulkanDescriptorIndexing(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, exts, feat, enabled));
        EXPECT_EQ(enabled.size(), 2u);
    }
    {
        featureProbe.descriptorIndexing = false;
        VkPhysicalDeviceDescriptorIndexingFeatures feat{};
        std::vector<const char *>                  enabled;
        EXPECT_FALSE(NegotiateVulkanDescriptorIndexing(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, feat, enabled));
    }
}

TEST_F(VulkanDeviceCapabilityTest, DescriptorHeapLayoutAndStandardSpirvMappingPlan)
{
    VulkanDescriptorHeapCapabilities caps;
    caps.supported                    = true;
    caps.enabled                      = true;
    caps.samplerHeapAlignment         = 256;
    caps.resourceHeapAlignment        = 256;
    caps.maxSamplerHeapSize           = 65536;
    caps.maxResourceHeapSize          = 4 * 1024 * 1024;
    caps.minSamplerHeapReservedRange  = 512;
    caps.minResourceHeapReservedRange = 2048;
    caps.samplerDescriptorSize        = 24;
    caps.samplerDescriptorAlignment   = 16;
    caps.imageDescriptorSize          = 48;
    caps.imageDescriptorAlignment     = 32;
    caps.bufferDescriptorSize         = 24;
    caps.bufferDescriptorAlignment    = 16;
    caps.maxPushDataSize              = 256;

    const auto metrics = VulkanDescriptorHeapMetrics::FromCapabilities(caps);
    ASSERT_TRUE(metrics.IsValid());
    // Heterogeneous stride aligns max(48, 24) up to max(32, 16) => 64; sampler aligns 24 up to 16 => 32.
    EXPECT_EQ(metrics.resourceStride, 64u);
    EXPECT_EQ(metrics.samplerStride, 32u);

    VulkanHeapBufferLayout resLayout;
    ASSERT_TRUE(ComputeVulkanHeapBufferLayout(metrics, 100u, false, resLayout));
    EXPECT_EQ(resLayout.usableBytes % caps.resourceHeapAlignment, 0u);
    EXPECT_EQ(resLayout.reservedOffset, resLayout.usableBytes);
    EXPECT_EQ(resLayout.reservedSize, caps.minResourceHeapReservedRange);
    EXPECT_EQ(resLayout.totalBytes, resLayout.usableBytes + caps.minResourceHeapReservedRange);

    // Zero reserved range must produce reservedOffset == 0 per VK_EXT_descriptor_heap VUID.
    auto zeroReservedCaps                        = caps;
    zeroReservedCaps.minResourceHeapReservedRange = 0;
    zeroReservedCaps.minSamplerHeapReservedRange  = 0;
    const auto zeroReservedMetrics               = VulkanDescriptorHeapMetrics::FromCapabilities(zeroReservedCaps);
    ASSERT_TRUE(zeroReservedMetrics.IsValid());
    VulkanHeapBufferLayout zeroResLayout;
    ASSERT_TRUE(ComputeVulkanHeapBufferLayout(zeroReservedMetrics, 100u, false, zeroResLayout));
    EXPECT_EQ(zeroResLayout.reservedSize, 0u);
    EXPECT_EQ(zeroResLayout.reservedOffset, 0u);
    EXPECT_EQ(zeroResLayout.totalBytes, zeroResLayout.usableBytes);

    // Exceeding maxResourceHeapSize is cleanly rejected.
    VulkanHeapBufferLayout tooBig;
    EXPECT_FALSE(ComputeVulkanHeapBufferLayout(metrics, 1000000u, false, tooBig));

    // Standard SPIR-V bindings map into deterministic [128..159] push offsets without touching [0..127].
    VulkanBindingPlan plan;
    auto             &set0 = plan.sets[0];
    set0.bindings.push_back({0, 0, 0, 1, 0, 0, ShaderResourceType::UNIFORM_BUFFER, ShaderStageFlags(ShaderStageFlagBit::VS)});
    set0.bindings.push_back({0, 1, 1, 1, 1, 0, ShaderResourceType::SAMPLED_IMAGE, ShaderStageFlags(ShaderStageFlagBit::FS)});
    set0.bindings.push_back({0, 2, 2, 1, 2, 0, ShaderResourceType::SAMPLER, ShaderStageFlags(ShaderStageFlagBit::FS)});
    auto &set2 = plan.sets[2];
    set2.bindings.push_back({2, 0, 0, 1, 0, 0, ShaderResourceType::STORAGE_BUFFER, ShaderStageFlags(ShaderStageFlagBit::CS)});

    VulkanShaderHeapMappingPlan mapped;
    std::string                 err;
    ASSERT_TRUE(BuildVulkanDescriptorHeapMappingPlan(plan, metrics, mapped, err)) << err;
    EXPECT_EQ(mapped.setCounts[0].resources, 2u);
    EXPECT_EQ(mapped.setCounts[0].samplers, 1u);
    EXPECT_EQ(mapped.setCounts[2].resources, 1u);
    ASSERT_EQ(mapped.vkMappings.size(), 4u);
    EXPECT_EQ(mapped.vkMappings[0].sourceData.pushIndex.pushOffset, kVulkanHeapSetBasePushOffset + 0u);
    EXPECT_EQ(mapped.vkMappings[1].sourceData.pushIndex.heapOffset, 64u);
    EXPECT_EQ(mapped.vkMappings[2].sourceData.pushIndex.pushOffset, kVulkanHeapSetBasePushOffset + MAX_SHADER_SETS * sizeof(uint32_t));
    EXPECT_EQ(mapped.vkMappings[3].sourceData.pushIndex.pushOffset, kVulkanHeapSetBasePushOffset + 2u * sizeof(uint32_t));

    // INPUT_ATTACHMENT explicitly fails mapping so caller falls back to DescriptorSet path.
    VulkanBindingPlan inputAttachPlan;
    inputAttachPlan.sets[0].bindings.push_back({0, 0, 0, 1, 0, 0, ShaderResourceType::INPUT_ATTACHMENT, ShaderStageFlags(ShaderStageFlagBit::FS)});
    VulkanShaderHeapMappingPlan rejected;
    EXPECT_FALSE(BuildVulkanDescriptorHeapMappingPlan(inputAttachPlan, metrics, rejected, err));
}
#endif
#endif
