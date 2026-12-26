//
// Created on 2026/10/28.
//

#include <core/platform/Platform.h>

#if !SKY_PLATFORM_IOS
    #include "VulkanDeviceCapabilities.h"
    #include <algorithm>
    #include <gtest/gtest.h>
    #include <set>
    #include <string>

using namespace sky::aurora;

namespace {
    // Compile-time check for the simplified 5-field VulkanConfig surface.
    template <class T>
    concept HasVulkanConfigLegacyFields = requires(const T &cfg) { cfg.bindingMode; } ||
                                          requires(const T &cfg) { cfg.allowTimelineSemaphore; } ||
                                          requires(const T &cfg) { cfg.allowRenderPass2; };
    static_assert(!HasVulkanConfigLegacyFields<VulkanConfig>, "Legacy VulkanConfig fields must be removed");
    static_assert(requires(const VulkanConfig &cfg) {
        cfg.dynamicRendering;
        cfg.allowSynchronization2;
        cfg.allowDescriptorIndexing;
        cfg.allowDepthStencilResolve;
        cfg.allowDedicatedTransferQueue;
    });

    struct FeatureProbe {
        bool                         timeline              = true;
        bool                         synchronization       = true;
        bool                         rendering             = true;
        bool                         localRead             = true;
        bool                         maintenance           = true;
        bool                         multiDrawIndirect     = true;
        bool                         firstInstanceIndirect = true;
        bool                         descriptorIndexing    = true;
        uint32_t                     calls                 = 0;
        std::vector<VkStructureType> structures;
    };
    struct FunctionProbe {
        std::vector<std::string> requested;
        std::set<std::string>    missing;
    };
    thread_local FeatureProbe  *features  = nullptr;
    thread_local FunctionProbe *functions = nullptr;

    void VKAPI_CALL QueryFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *value)
    {
        ++features->calls;
        value->features.samplerAnisotropy         = VK_TRUE;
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
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: {
                auto          *idx = static_cast<VkPhysicalDeviceDescriptorIndexingFeatures *>(static_cast<void *>(entry));
                const VkBool32 enabled                                     = features->descriptorIndexing ? VK_TRUE : VK_FALSE;
                idx->shaderSampledImageArrayNonUniformIndexing             = enabled;
                idx->shaderStorageImageArrayNonUniformIndexing             = enabled;
                idx->shaderStorageBufferArrayNonUniformIndexing            = enabled;
                idx->descriptorBindingSampledImageUpdateAfterBind          = enabled;
                idx->descriptorBindingStorageImageUpdateAfterBind          = enabled;
                idx->descriptorBindingStorageBufferUpdateAfterBind         = enabled;
                idx->descriptorBindingUpdateUnusedWhilePending             = enabled;
                idx->descriptorBindingPartiallyBound                       = enabled;
                idx->runtimeDescriptorArray                                = enabled;
                break;
            }
            default: ADD_FAILURE() << "Unexpected feature structure " << entry->sType; break;
            }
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
    VulkanDeviceFunctions MakeCore12BaseFunctions()
    {
        VulkanDeviceFunctions fn;
        fn.vkQueueSubmit        = reinterpret_cast<PFN_vkQueueSubmit>(NativeEntry);
        fn.vkCmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(NativeEntry);
        fn.vkDestroyRenderPass  = reinterpret_cast<PFN_vkDestroyRenderPass>(NativeEntry);
        return fn;
    }
    class VulkanDeviceCapabilityTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            features  = &featureProbe;
            functions = &functionProbe;
        }
        void TearDown() override
        {
            features  = nullptr;
            functions = nullptr;
        }
        FeatureProbe  featureProbe;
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
    EXPECT_TRUE(negotiated.synchronization2);
    EXPECT_TRUE(negotiated.depthStencilResolve);
    EXPECT_EQ(negotiated.draw.shaderDrawParameters, VK_TRUE);
    EXPECT_EQ(negotiated.timeline.timelineSemaphore, VK_TRUE);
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
    EXPECT_TRUE(negotiated.synchronization2);
    EXPECT_TRUE(negotiated.depthStencilResolve);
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
    EXPECT_TRUE(negotiated.synchronization2);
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

TEST_F(VulkanDeviceCapabilityTest, Vulkan12FloorRejectsMissingTimelineOrRenderPass2)
{
    // Bare Vulkan 1.1 without required KHR timeline/RP2 extensions is rejected.
    {
        VulkanDeviceNegotiation baseline;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, {}, baseline), nullptr);
        EXPECT_EQ(featureProbe.calls, 0U);
    }

    // Vulkan 1.1 missing either VK_KHR_timeline_semaphore or VK_KHR_create_renderpass2 is rejected.
    for (const auto *missing : {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME}) {
        SCOPED_TRACE(missing);
        auto extensions = Extensions(
            {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
        std::erase_if(extensions, [&](const auto &extension) { return std::strcmp(extension.extensionName, missing) == 0; });
        VulkanDeviceNegotiation negotiated;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, extensions, negotiated), nullptr);
    }

    // Physical device reporting timelineSemaphore == VK_FALSE is rejected on both Vulkan 1.1 and Vulkan 1.2+.
    featureProbe.timeline = false;
    {
        const auto              exts = Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
        VulkanDeviceNegotiation neg11, neg12;
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, exts, neg11), nullptr);
        EXPECT_NE(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_2, {}, neg12), nullptr);
    }
}

TEST_F(VulkanDeviceCapabilityTest, Sync2FallbackNegotiatesCleanlyWhenSync2MissingFalseOrDisabled)
{
    // Vulkan 1.1 with required timeline + RP2 but no sync2 extension falls back to sync1 cleanly.
    {
        const auto              exts = Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, exts, negotiated), nullptr);
        EXPECT_FALSE(negotiated.synchronization2);
        EXPECT_EQ(negotiated.synchronization.synchronization2, VK_FALSE);
        EXPECT_EQ(negotiated.draw.pNext, &negotiated.timeline);
        EXPECT_EQ(negotiated.timeline.pNext, nullptr);
        EXPECT_EQ(EnabledExtensions(negotiated),
                  (std::set<std::string>{VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME}));
        EXPECT_EQ(std::count(featureProbe.structures.begin(), featureProbe.structures.end(),
                             VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES),
                  0);
    }

    // Advertised sync2 extension with false physical device feature falls back without enabling the extension.
    {
        featureProbe.structures.clear();
        featureProbe.synchronization = false;
        const auto exts =
            Extensions({VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME});
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_1, exts, negotiated), nullptr);
        EXPECT_FALSE(negotiated.synchronization2);
        EXPECT_FALSE(EnabledExtensions(negotiated).contains(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME));
        EXPECT_EQ(negotiated.timeline.pNext, nullptr);
    }

    // Config allowSynchronization2 = false disables sync2 even on Vulkan 1.3 core.
    {
        featureProbe.structures.clear();
        featureProbe.synchronization = true;
        VulkanConfig cfg;
        cfg.allowSynchronization2 = false;
        VulkanDeviceNegotiation negotiated;
        ASSERT_EQ(NegotiateVulkanDevice(QueryFeatures, VK_NULL_HANDLE, VK_API_VERSION_1_3, {}, negotiated, cfg), nullptr);
        EXPECT_FALSE(negotiated.synchronization2);
        EXPECT_TRUE(negotiated.dynamicRendering);
        EXPECT_EQ(negotiated.timeline.pNext, &negotiated.rendering);
        EXPECT_EQ(std::count(featureProbe.structures.begin(), featureProbe.structures.end(),
                             VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES),
                  0);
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
    VulkanDeviceFunctions fn = MakeCore12BaseFunctions();
    fn.vkCmdBeginRendering   = reinterpret_cast<PFN_vkCmdBeginRendering>(NativeEntry);
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_1, false, fn);
    ASSERT_EQ(functionProbe.requested.size(), 9U);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, false, true));
    EXPECT_EQ(fn.vkCmdBeginRendering, nullptr);
    EXPECT_EQ(fn.vkCmdEndRendering, nullptr);
    for (const auto &name : functionProbe.requested)
        EXPECT_TRUE(name.ends_with("KHR")) << name;
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkQueueSubmit2KHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkGetSemaphoreCounterValueKHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCreateRenderPass2KHR"), 1);

    // Sync1 fallback still requires timeline + RP2 KHR entry points (7 total), clearing sync2 pointers.
    functionProbe.requested.clear();
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_1, false, fn, false, false);
    ASSERT_EQ(functionProbe.requested.size(), 7U);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, false, false));
    EXPECT_EQ(fn.vkQueueSubmit2, nullptr);
    EXPECT_EQ(fn.vkCmdPipelineBarrier2, nullptr);
    EXPECT_NE(fn.vkGetSemaphoreCounterValue, nullptr);
    EXPECT_NE(fn.vkCreateRenderPass2, nullptr);
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan13UsesCoreCommandsWithoutRequiringKHRExports)
{
    VulkanDeviceFunctions fn = MakeCore12BaseFunctions();
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, fn);
    ASSERT_EQ(functionProbe.requested.size(), 11U);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, true, true));
    for (const auto &name : functionProbe.requested)
        EXPECT_FALSE(name.ends_with("KHR")) << name;
}

TEST_F(VulkanDeviceCapabilityTest, Vulkan12LoadsTheCorrectMixedCommandFamilies)
{
    VulkanDeviceFunctions fn = MakeCore12BaseFunctions();
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_2, true, fn);
    EXPECT_TRUE(HasVulkanRequiredFunctions(fn, true, true));
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkGetSemaphoreCounterValue"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCreateRenderPass2"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkQueueSubmit2KHR"), 1);
    EXPECT_EQ(std::count(functionProbe.requested.begin(), functionProbe.requested.end(), "vkCmdBeginRenderingKHR"), 1);
}

TEST_F(VulkanDeviceCapabilityTest, AnEnabledFeatureWithAMissingRequiredCommandIsRejected)
{
    VulkanDeviceFunctions baseline = MakeCore12BaseFunctions();
    LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_2, false, baseline, false, false);
    ASSERT_TRUE(HasVulkanRequiredFunctions(baseline, false, false));
    {
        VulkanDeviceFunctions missingSubmit = baseline;
        missingSubmit.vkQueueSubmit         = nullptr;
        EXPECT_FALSE(HasVulkanRequiredFunctions(missingSubmit, false, false));
        VulkanDeviceFunctions missingBarrier = baseline;
        missingBarrier.vkCmdPipelineBarrier  = nullptr;
        EXPECT_FALSE(HasVulkanRequiredFunctions(missingBarrier, false, false));
        VulkanDeviceFunctions missingDestroyRp = baseline;
        missingDestroyRp.vkDestroyRenderPass   = nullptr;
        EXPECT_FALSE(HasVulkanRequiredFunctions(missingDestroyRp, false, false));
    }

    for (const auto *missing : {"vkQueueSubmit2KHR", "vkCmdPipelineBarrier2KHR", "vkGetSemaphoreCounterValueKHR", "vkWaitSemaphoresKHR",
                                "vkSignalSemaphoreKHR", "vkCreateRenderPass2KHR", "vkCmdBeginRenderPass2KHR", "vkCmdNextSubpass2KHR",
                                "vkCmdEndRenderPass2KHR", "vkCmdBeginRenderingKHR", "vkCmdEndRenderingKHR"}) {
        functionProbe.missing    = {missing};
        VulkanDeviceFunctions fn = MakeCore12BaseFunctions();
        LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_1, true, fn);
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

TEST_F(VulkanDeviceCapabilityTest, DescriptorIndexingNegotiatesCore12AndVulkan11Extensions)
{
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
        LoadVulkanPromotedFunctions(QueryFunction, VK_NULL_HANDLE, VK_API_VERSION_1_3, true, fn, true);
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
#endif
