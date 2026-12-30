//
// Created by blues on 2026/3/29.
//

#pragma once

#include <VulkanBuffer.h>
#include <VulkanCommandPool.h>
#include <VulkanFunctions.h>
#include <VulkanImage.h>
#include <VulkanQueue.h>
#include <VulkanSampler.h>
#include <VulkanShader.h>
#include <aurora/rhi/Device.h>
#include <common/FrameObjectCache.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include <vk_mem_alloc.h>

namespace sky::aurora {
    class FrameTransientPool;
    struct VulkanCachedRenderPass;
    class VulkanRenderPassCache;
    class VulkanBindlessTable;

    class VulkanDevice;
    class VulkanInstance;

    constexpr uint32_t MAX_VULKAN_RENDER_PASS_ATTACHMENTS = MAX_COLOR_ATTACHMENTS * 2 + 2;

    struct VulkanCachedFramebuffer {
        VulkanCachedFramebuffer(VulkanDevice &device, std::shared_ptr<VulkanCachedRenderPass> pass, VkFramebuffer fb) noexcept;
        ~VulkanCachedFramebuffer();

        VulkanDevice                           &device;
        std::shared_ptr<VulkanCachedRenderPass> renderPass;
        VkFramebuffer                           handle = VK_NULL_HANDLE;
    };

    struct VulkanFramebufferAttachmentKey {
        uint64_t           imageId = 0;
        VulkanImageViewKey view{};

        bool operator==(const VulkanFramebufferAttachmentKey &) const noexcept = default;
    };

    struct VulkanFramebufferKey {
        uint64_t                                                                       renderPassIdentity = 0;
        VkRenderPass                                                                   renderPassHandle   = VK_NULL_HANDLE;
        uint32_t                                                                       width              = 0;
        uint32_t                                                                       height             = 0;
        uint32_t                                                                       layers             = 1;
        uint32_t                                                                       attachmentCount    = 0;
        std::array<VulkanFramebufferAttachmentKey, MAX_VULKAN_RENDER_PASS_ATTACHMENTS> attachments{};
        uint64_t                                                                       hash = 0;

        void FinalizeHash() noexcept;
        bool operator==(const VulkanFramebufferKey &other) const noexcept;
    };

    struct VulkanFramebufferKeyHash {
        size_t operator()(const VulkanFramebufferKey &key) const noexcept
        {
            return static_cast<size_t>(key.hash);
        }
    };

    using VulkanFramebufferEntry = std::shared_ptr<VulkanCachedFramebuffer>;
    using VulkanFramebufferCache = FrameObjectCache<VulkanFramebufferKey, VulkanFramebufferEntry, VulkanFramebufferKeyHash>;

    class VulkanDevice : public Device {
    public:
        explicit VulkanDevice(VulkanInstance &inst);
        ~VulkanDevice() override;

        Fence     *CreateFence(const Fence::Descriptor &desc) override;
        Semaphore *CreateSema(const Semaphore::Descriptor &desc) override;

        Buffer    *CreateBuffer(const Buffer::Descriptor &desc) override;
        Image     *CreateImage(const Image::Descriptor &desc) override;
        Sampler   *CreateSampler(const Sampler::Descriptor &desc) override;
        SwapChain *CreateSwapChain(const SwapChain::Descriptor &desc) override;

        ShaderFunction *CreateShaderFunction(const ShaderFunction::Descriptor &desc) override;
        Shader         *CreateShader(const Shader::Descriptor &desc) override;

        PixelFormatFeatureFlags GetFormatFeatureFlags(PixelFormat format) const override;

        std::variant<FrameError, std::unique_ptr<IRenderBackend>>
        CreateRenderBackend(const RenderBackendInit &init = {}) override;

        TransientMemoryRequirements GetTransientBufferMemoryRequirements(const Buffer::Descriptor &desc) const override;
        TransientMemoryRequirements GetTransientImageMemoryRequirements(const Image::Descriptor &desc) const override;
        TransientMemoryHeap        *CreateTransientHeap(TransientHeapClass heapClass, uint64_t size, uint64_t alignment, uint32_t memoryTypeBits) override;
        Buffer                     *CreateAliasingBuffer(TransientMemoryHeap &heap, uint64_t offset, const Buffer::Descriptor &desc) override;
        Image                      *CreateAliasingImage(TransientMemoryHeap &heap, uint64_t offset, const Image::Descriptor &desc) override;
        bool                        SetTransientAliasingMode(TransientAliasingMode mode) override;
        TransientAliasingMode       GetTransientAliasingMode() const override;

        std::variant<FrameError, BindlessHandle> RegisterBindlessImage(Image *image, BindlessResourceKind kind) override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset = 0, uint64_t range = 0) override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(Sampler *sampler) override;
        FrameOperationResult                     UnregisterBindless(BindlessHandle handle) override;

        Queue       *GetQueue(QueueType type) override;
        CommandPool *CreateCommandPool(QueueType type) override;

        VkDevice GetNativeHandle() const
        {
            return device;
        }
        VkPhysicalDevice GetGpuHandle() const
        {
            return gpu;
        }
        VmaAllocator GetAllocator() const
        {
            return allocator;
        }
        const VulkanDeviceFunctions &GetDeviceFn() const
        {
            return deviceFn;
        }
        const VkPhysicalDeviceMemoryProperties &GetMemoryProperties() const
        {
            return memoryProperties;
        }
        const VkPhysicalDeviceLimits &GetLimits() const noexcept
        {
            return gpuProperties.properties.limits;
        }
        VulkanInstance &GetVulkanInstance() const
        {
            return instance;
        }

        uint32_t GetQueueFamilyIndex(QueueType type) const;

        FrameTransientPool &GetTransientPool() noexcept
        {
            return *transientPool;
        }
        FramePipelineCache &GetFramePipelineCache() noexcept
        {
            return pipelineCache;
        }
        FrameComputePipelineCache &GetFrameComputePipelineCache() noexcept
        {
            return computePipelineCache;
        }
        VulkanRenderPassCache &GetRenderPassCache() noexcept
        {
            return *renderPassCache;
        }
        VulkanFramebufferCache &GetFramebufferCache() noexcept
        {
            return framebufferCache;
        }
        const VulkanFramebufferCache &GetFramebufferCache() const noexcept
        {
            return framebufferCache;
        }
        std::variant<FrameError, VulkanFramebufferEntry> AcquireFramebuffer(VulkanFramebufferKey                    key,
                                                                            std::shared_ptr<VulkanCachedRenderPass> renderPass,
                                                                            std::span<const VkImageView>            views);
        void InvalidateImageFramebuffers(uint64_t imageId) noexcept;
        bool HasIndependentBlend() const noexcept
        {
            return gpuFeatures.independentBlend == VK_TRUE;
        }
        bool HasStoreOpNone() const noexcept
        {
            return storeOpNone;
        }

        bool HasSwapchainMaintenance() const noexcept
        {
            return swapchainMaintenance;
        }
        bool IsDynamicRenderingRequested() const noexcept
        {
            return dynamicRenderingRequested;
        }
        bool IsDynamicRenderingSupported() const noexcept
        {
            return dynamicRenderingSupported;
        }
        // Reports the usable rendering path, including device dispatch availability.
        bool IsDynamicRenderingEnabled() const noexcept
        {
            return dynamicRenderingEnabled;
        }
        bool HasDynamicRenderingLocalRead() const noexcept
        {
            return dynamicRenderingLocalRead;
        }
        bool IsSynchronization2Enabled() const noexcept
        {
            return synchronization2Enabled;
        }
        bool IsDepthStencilResolveEnabled() const noexcept
        {
            return depthStencilResolveEnabled;
        }
        bool HasDedicatedTransferQueue() const noexcept
        {
            return dedicatedTransferQueue;
        }
        bool HasGeometryShader() const noexcept
        {
            return gpuFeatures.geometryShader == VK_TRUE;
        }
        bool HasTessellationShader() const noexcept
        {
            return gpuFeatures.tessellationShader == VK_TRUE;
        }
        bool IsDescriptorIndexingEnabled() const noexcept
        {
            return descriptorIndexingEnabled;
        }
        VulkanBindlessTable *GetBindlessTable() const noexcept
        {
            return bindlessTable.get();
        }
        VkResolveModeFlags GetSupportedDepthResolveModes() const;
        uint8_t            GetSupportedDepthResolveModeMask() const noexcept;
        VkResult           GetImageFormatProperties2D(VkFormat format, VkImageUsageFlags usage, VkImageFormatProperties &out) const;

    private:
        bool                                    dynamicRenderingRequested  = false;
        bool                                    dynamicRenderingSupported  = false;
        bool                                    dynamicRenderingEnabled    = false;
        bool                                    dynamicRenderingLocalRead  = false;
        bool                                    synchronization2Enabled    = false;
        bool                                    depthStencilResolveEnabled = false;
        bool                                    dedicatedTransferQueue     = false;
        bool                                    descriptorIndexingEnabled  = false;
        bool                                    descriptorIndexingUniforms = false;
        bool                                    swapchainMaintenance       = false;
        bool                                    storeOpNone                = false;
        std::unique_ptr<VulkanBindlessTable>    bindlessTable;
        std::unique_ptr<FrameTransientPool>     transientPool;
        FramePipelineCache                     pipelineCache;
        FrameComputePipelineCache              computePipelineCache;
        std::unique_ptr<VulkanRenderPassCache> renderPassCache;
        VulkanFramebufferCache                 framebufferCache;
        bool                                   OnInit(const DeviceInit &init) override;
        void                                   UpdateDeviceCaps() override;
        std::string                            GetDeviceInfo() const override;
        API                                    GetAPI() const override
        {
            return API::VULKAN;
        }
        void WaitIdle() const override;

        bool CreateDevice();
        bool CreateAllocator();

        VulkanInstance &instance;

        VkPhysicalDevice      gpu       = VK_NULL_HANDLE;
        VkDevice              device    = VK_NULL_HANDLE;
        VmaAllocator          allocator = VK_NULL_HANDLE;
        VulkanDeviceFunctions deviceFn  = {};

        std::array<std::unique_ptr<VulkanQueue>, 3> queues; // by QueueType

        uint32_t graphicsQueueFamily = 0;
        uint32_t computeQueueFamily  = 0;
        uint32_t transferQueueFamily = 0;

        VkPhysicalDeviceProperties2 gpuProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};

        VkPhysicalDeviceFeatures gpuFeatures = {};

        // Cached immutable device capabilities; bypassed automatically if a test hooks instance functions.
        std::array<PixelFormatFeatureFlags, static_cast<size_t>(PixelFormat::MAX)>         cachedFormatFeatures{};
        PFN_vkGetPhysicalDeviceFormatProperties                                            cachedFormatPropsFn      = nullptr;
        PFN_vkGetPhysicalDeviceProperties2                                                 cachedProps2Fn           = nullptr;
        PFN_vkGetPhysicalDeviceImageFormatProperties                                       cachedImageFormatPropsFn = nullptr;
        VkResolveModeFlags                                                                 cachedDepthResolveModes  = 0;
        bool                                                                               hasCachedCapabilities    = false;
        mutable std::mutex                                                                 imageFormatCacheMutex;
        mutable std::unordered_map<uint64_t, std::pair<VkResult, VkImageFormatProperties>> imageFormatCache;

        // memory properties
        VkPhysicalDeviceMemoryProperties memoryProperties = {};

        std::vector<const char *> enabledExtensions;
    };

} // namespace sky::aurora
