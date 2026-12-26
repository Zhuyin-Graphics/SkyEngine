//
// Created on 2026/12/26.
//

#include <core/platform/Platform.h>

#if !SKY_PLATFORM_IOS
    #include "VulkanAllocationCallbacks.h"
#endif

#include <aurora/rdg/FrameBindings.h>
#include <aurora/rhi/Device.h>
#include <common/FrameEncodingDispatcher.h>
#include <common/RenderPassPlanner.h>
#include <common/TransientHeapPlanner.h>
#include <core/async/ThreadPool.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/memory/ScratchArena.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <initializer_list>
#include <latch>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace sky;
using namespace sky::aurora;

namespace {

    constexpr uint64_t kMemTestGraphId = 9001u;

    uint8_t PatternByte(size_t index, uint8_t seed) noexcept
    {
        return static_cast<uint8_t>((index * 37u + static_cast<size_t>(seed) * 19u + 0xA5u) & 0xFFu);
    }

    void FillPattern(void *ptr, size_t size, uint8_t seed) noexcept
    {
        auto *bytes = static_cast<uint8_t *>(ptr);
        for (size_t i = 0; i < size; ++i) {
            bytes[i] = PatternByte(i, seed);
        }
    }

    bool VerifyPattern(const void *ptr, size_t size, uint8_t seed) noexcept
    {
        const auto *bytes = static_cast<const uint8_t *>(ptr);
        for (size_t i = 0; i < size; ++i) {
            if (bytes[i] != PatternByte(i, seed)) {
                return false;
            }
        }
        return true;
    }

    struct MemDummyBuffer final : Buffer {
        Device    *dev = nullptr;
        Descriptor desc;

        explicit MemDummyBuffer(Device *d, const Descriptor &in)
            : dev(d)
            , desc(in)
        {
        }

        const Device *GetDevice() const noexcept override
        {
            return dev;
        }

        uint64_t GetSize() const override
        {
            return desc.size;
        }

        const Descriptor &GetDescriptor() const override
        {
            return desc;
        }
    };

    struct MemDummyImage final : Image {
        Device    *dev = nullptr;
        Descriptor desc;

        explicit MemDummyImage(Device *d, const Descriptor &in)
            : dev(d)
            , desc(in)
        {
        }

        const Device *GetDevice() const noexcept override
        {
            return dev;
        }

        const Descriptor &GetDescriptor() const noexcept override
        {
            return desc;
        }

        uint64_t GetMipLayerCount() const noexcept override
        {
            return static_cast<uint64_t>(desc.mipLevels) * static_cast<uint64_t>(desc.arrayLayers);
        }
    };

    struct MemDummyDevice final : Device {
        MemDummyDevice()
        {
            capability.supportsTransientHeapAliasing = true;
            capability.supportsMemoryless            = true;
            capability.maxTileColorBytesPerPixel     = 64u;
        }

        API GetAPI() const override
        {
            return API::VULKAN;
        }

        void WaitIdle() const override
        {
        }

        Fence *CreateFence(const Fence::Descriptor &) override
        {
            return nullptr;
        }

        sky::aurora::Semaphore *CreateSema(const sky::aurora::Semaphore::Descriptor &) override
        {
            return nullptr;
        }

        Buffer *CreateBuffer(const Buffer::Descriptor &d) override
        {
            return new MemDummyBuffer(this, d);
        }

        Image *CreateImage(const Image::Descriptor &d) override
        {
            return new MemDummyImage(this, d);
        }

        Sampler *CreateSampler(const Sampler::Descriptor &) override
        {
            return nullptr;
        }

        ResourceGroup *CreateResourceGroup(const ResourceGroup::Descriptor &) override
        {
            return nullptr;
        }

        DescriptorHeap *CreateDescriptorHeap(const DescriptorHeap::Descriptor &) override
        {
            return nullptr;
        }

        SwapChain *CreateSwapChain(const SwapChain::Descriptor &) override
        {
            return nullptr;
        }

        ShaderFunction *CreateShaderFunction(const ShaderFunction::Descriptor &) override
        {
            return nullptr;
        }

        Shader *CreateShader(const Shader::Descriptor &) override
        {
            return nullptr;
        }

        GraphicsPipeline *CreatePipelineState(const GraphicsPipeline::Descriptor &) override
        {
            return nullptr;
        }

        ComputePipeline *CreatePipelineState(const ComputePipeline::Descriptor &) override
        {
            return nullptr;
        }

        PixelFormatFeatureFlags GetFormatFeatureFlags(PixelFormat) const override
        {
            return {};
        }

        DeviceFrameContext *CreateFrameContext(const DeviceFrameContextInitInfo &) override
        {
            return nullptr;
        }

        DirectFrameContext *CreateDirectFrameContext(const DeviceFrameContextInitInfo &) override
        {
            return nullptr;
        }

        Queue *GetQueue(QueueType) override
        {
            return nullptr;
        }

        CommandPool *CreateCommandPool(QueueType) override
        {
            return nullptr;
        }

        bool OnInit(const DeviceInit &) override
        {
            return true;
        }

        void UpdateDeviceCaps() override
        {
        }
    };

    struct MemDummyShader final : Shader {
        ShaderReflection refl;

        explicit MemDummyShader(ShaderReflection r)
            : refl(std::move(r))
        {
        }

        const ShaderReflection &GetReflection() const override
        {
            return refl;
        }
    };

    FrameGraphImage MakeTransientColorImage(PixelFormat fmt, uint32_t w, uint32_t h)
    {
        FrameGraphImage img;
        img.transient          = true;
        img.initial            = ImageLayout::UNDEFINED;
        img.final              = ImageLayout::GENERAL;
        img.descriptor.format  = fmt;
        img.descriptor.extent  = {w, h, 1u};
        img.descriptor.samples = SampleCount::X1;
        img.descriptor.usage   = ImageUsageFlagBit::RENDER_TARGET;
        img.descriptor.memory  = MemoryType::GPU_ONLY;
        return img;
    }

    FrameGraphImage MakeTransientDepthImage(uint32_t w, uint32_t h)
    {
        FrameGraphImage img;
        img.transient          = true;
        img.initial            = ImageLayout::UNDEFINED;
        img.final              = ImageLayout::GENERAL;
        img.descriptor.format  = PixelFormat::D32;
        img.descriptor.extent  = {w, h, 1u};
        img.descriptor.samples = SampleCount::X1;
        img.descriptor.usage   = ImageUsageFlagBit::DEPTH_STENCIL;
        img.descriptor.memory  = MemoryType::GPU_ONLY;
        return img;
    }

    FrameGraphImage MakeImportedColorImage(MemDummyDevice &dev, PixelFormat fmt, uint32_t w, uint32_t h)
    {
        Image::Descriptor desc;
        desc.format = fmt;
        desc.extent = {w, h, 1u};
        desc.usage  = ImageUsageFlagBit::RENDER_TARGET;
        desc.memory = MemoryType::GPU_ONLY;

        FrameGraphImage img;
        img.image      = ImagePtr(dev.CreateImage(desc));
        img.descriptor = desc;
        img.initial    = ImageLayout::UNDEFINED;
        img.final      = ImageLayout::TRANSFER_SRC;
        img.transient  = false;
        return img;
    }

    ShaderPtr MakeInputAttachmentShader(std::initializer_list<uint32_t> slots)
    {
        ShaderReflection refl;
        refl.complete     = true;
        refl.kind         = ShaderReflectionKind::PROGRAM;
        refl.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
        refl.stages       = ShaderStageFlagBit::VS | ShaderStageFlagBit::FS;
        uint32_t binding  = 0u;
        for (const uint32_t slot : slots) {
            ShaderResource res;
            res.name                 = "gInput" + std::to_string(slot);
            res.type                 = ShaderResourceType::INPUT_ATTACHMENT;
            res.set                  = 1u;
            res.binding              = binding;
            res.access               = ShaderResourceAccess::READ_ONLY;
            res.stages               = ShaderStageFlagBit::FS;
            res.texture              = {ShaderTextureDimension::D2, ShaderScalarType::FLOAT, 4u, false, false};
            res.declarationOwner     = "test/mem_deferred";
            res.inputAttachmentIndex = slot;
            refl.resources.push_back(res);
            refl.declarations.push_back(res);
            refl.nativeBindings.push_back({1u, binding, ShaderStageFlagBit::FS, binding, ShaderNativeCategory::DESCRIPTOR, 1u, 1u});
            ++binding;
        }
        return ShaderPtr(new MemDummyShader(std::move(refl)));
    }

    FrozenFrameGraph BuildDeferredTestGraph(MemDummyDevice &device)
    {
        FrameGraphData     data;
        Buffer::Descriptor srcDesc{512u, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY};
        Buffer::Descriptor dstDesc{512u, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_ONLY};
        data.buffers.push_back({BufferPtr(device.CreateBuffer(srcDesc)), 512u, CopyBufferState::COPY_SOURCE, CopyBufferState::COPY_SOURCE, true});
        data.buffers.push_back(
            {BufferPtr(device.CreateBuffer(dstDesc)), 512u, CopyBufferState::COMMON, CopyBufferState::COPY_DESTINATION, false});

        data.images.push_back(MakeTransientColorImage(PixelFormat::RGBA8_UNORM, 128u, 128u));
        data.images.push_back(MakeTransientColorImage(PixelFormat::RGBA16_SFLOAT, 128u, 128u));
        data.images.push_back(MakeTransientDepthImage(128u, 128u));
        data.images.push_back(MakeImportedColorImage(device, PixelFormat::RGBA16_SFLOAT, 128u, 128u));

        {
            FrameRasterPass gbuffer;
            gbuffer.colors = {
                {GraphImageHandle{kMemTestGraphId, 0u}, LoadOp::CLEAR, StoreOp::STORE},
                {GraphImageHandle{kMemTestGraphId, 1u}, LoadOp::CLEAR, StoreOp::STORE},
            };
            gbuffer.depth = RasterDepthAttachment{GraphImageHandle{kMemTestGraphId, 2u}, LoadOp::CLEAR, StoreOp::STORE, 1.0f};
            data.passes.push_back(std::move(gbuffer));
        }
        {
            BufferCopyPass copy;
            copy.source      = GraphBufferHandle{kMemTestGraphId, 0u};
            copy.destination = GraphBufferHandle{kMemTestGraphId, 1u};
            copy.size        = 512u;
            data.passes.push_back(copy);
        }
        {
            FrameRasterPass lighting;
            lighting.colors           = {{GraphImageHandle{kMemTestGraphId, 3u}, LoadOp::CLEAR, StoreOp::STORE}};
            lighting.inputAttachments = {
                {0u, GraphImageHandle{kMemTestGraphId, 0u}, {}},
                {1u, GraphImageHandle{kMemTestGraphId, 1u}, {}},
            };
            RasterDraw draw;
            draw.shader              = MakeInputAttachmentShader({0u, 1u});
            draw.command.vertexCount = 3u;
            RasterBindingDraft draft;
            draft.inputAttachments = {
                {1u, 0u, GraphImageHandle{kMemTestGraphId, 0u}, {}},
                {1u, 1u, GraphImageHandle{kMemTestGraphId, 1u}, {}},
            };
            static_cast<void>(SetRasterBindings(draw, std::move(draft)));
            lighting.draws.push_back(std::move(draw));
            data.passes.push_back(std::move(lighting));
        }

        data.exports.push_back({GraphBufferHandle{kMemTestGraphId, 1u}, 0u, 512u});
        data.imageExports.push_back(GraphImageHandle{kMemTestGraphId, 3u});
        return FrozenFrameGraph(kMemTestGraphId, std::move(data));
    }

    std::vector<TransientAllocationItem> BuildTransientWorkload()
    {
        constexpr uint64_t                   KiB = 1024ull;
        constexpr uint64_t                   MiB = 1024ull * 1024ull;
        std::vector<TransientAllocationItem> items;
        items.reserve(32u);

        for (uint32_t i = 0; i < 32u; ++i) {
            TransientAllocationItem item;
            item.resourceIndex  = i;
            item.isImage        = (i % 4u) != 0u;
            item.heapClass      = (i % 4u == 0u) ? TransientHeapClass::BUFFER
                                                 : ((i % 4u == 1u) ? TransientHeapClass::TEXTURE_RT_DS
                                                                   : ((i % 4u == 2u) ? TransientHeapClass::TEXTURE_NON_RT
                                                                                     : TransientHeapClass::TEXTURE_MSAA));
            item.memoryTypeBits = ((i / 8u) % 2u == 0u) ? 0x1u : 0x2u;
            item.size           = (256u + (i % 5u) * 256u) * KiB;
            item.alignment      = item.isImage ? (64u * KiB) : 256u;
            item.firstPass      = (i % 6u) * 2u;
            item.lastPass       = item.firstPass + 1u + (i % 2u);
            if (i == 1u) {
                item.size = 2u * MiB;
            }
            items.push_back(item);
        }
        return items;
    }

} // namespace

#if !SKY_PLATFORM_IOS

TEST(VulkanMemoryTest, AllocationCallbacksStructAndNullFreeSafety)
{
    const VkAllocationCallbacks *cb = GetVulkanAllocationCallbacks();
    ASSERT_NE(cb, nullptr);
    EXPECT_EQ(GetVulkanAllocationCallbacks(), cb);

    EXPECT_NE(cb->pfnAllocation, nullptr);
    EXPECT_NE(cb->pfnReallocation, nullptr);
    EXPECT_NE(cb->pfnFree, nullptr);
    EXPECT_EQ(cb->pfnInternalAllocation, nullptr);
    EXPECT_EQ(cb->pfnInternalFree, nullptr);

    cb->pfnFree(cb->pUserData, nullptr);
    cb->pfnFree(cb->pUserData, nullptr);
}

TEST(VulkanMemoryTest, AllocationAlignmentsZeroInvalidAndOverflow)
{
    const VkAllocationCallbacks *cb = GetVulkanAllocationCallbacks();
    ASSERT_NE(cb, nullptr);

    constexpr std::array<size_t, 10> kValidAligns = {1u, 4u, 8u, 16u, 32u, 64u, 128u, 256u, 4096u, 65536u};
    constexpr std::array<size_t, 4>  kSizes       = {1u, 33u, 4096u, 80000u};

    for (size_t a = 0; a < kValidAligns.size(); ++a) {
        const size_t align = kValidAligns[a];
        for (size_t s = 0; s < kSizes.size(); ++s) {
            const size_t size = kSizes[s];
            void        *ptr  = cb->pfnAllocation(cb->pUserData, size, align, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
            ASSERT_NE(ptr, nullptr) << "size=" << size << " align=" << align;
            EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % align, 0u) << "size=" << size << " align=" << align;
            const auto seed = static_cast<uint8_t>((a * 17u + s * 7u + 1u) & 0xFFu);
            FillPattern(ptr, size, seed);
            EXPECT_TRUE(VerifyPattern(ptr, size, seed));
            cb->pfnFree(cb->pUserData, ptr);
        }

        // Zero-size request with valid alignment returns nullptr or a valid freeable aligned pointer.
        void *zeroPtr = cb->pfnAllocation(cb->pUserData, 0u, align, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
        if (zeroPtr != nullptr) {
            EXPECT_EQ(reinterpret_cast<uintptr_t>(zeroPtr) % align, 0u);
            cb->pfnFree(cb->pUserData, zeroPtr);
        }
    }

    // Zero and non-power-of-two alignments must be rejected with nullptr.
    constexpr std::array<size_t, 8> kBadAligns = {0u, 3u, 5u, 6u, 12u, 24u, 48u, 96u};
    for (const size_t badAlign : kBadAligns) {
        EXPECT_EQ(cb->pfnAllocation(cb->pUserData, 256u, badAlign, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE), nullptr) << "align=" << badAlign;
        EXPECT_EQ(cb->pfnAllocation(cb->pUserData, 0u, badAlign, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND), nullptr) << "align=" << badAlign;
    }

    // Arithmetic overflow sizes must fail cleanly with nullptr.
    EXPECT_EQ(cb->pfnAllocation(cb->pUserData, SIZE_MAX, 16u, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE), nullptr);
    EXPECT_EQ(cb->pfnAllocation(cb->pUserData, SIZE_MAX, 4096u, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE), nullptr);
    EXPECT_EQ(cb->pfnAllocation(cb->pUserData, SIZE_MAX - 1u, 64u, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE), nullptr);
}

TEST(VulkanMemoryTest, ReallocationSpecComplianceAndFailurePreservesOriginal)
{
    const VkAllocationCallbacks *cb = GetVulkanAllocationCallbacks();
    ASSERT_NE(cb, nullptr);

    // Realloc(nullptr, 0, align) returns nullptr.
    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, nullptr, 0u, 16u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT), nullptr);
    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, nullptr, 0u, 64u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT), nullptr);

    // Realloc(nullptr, size, align) behaves like pfnAllocation.
    void *ptr = cb->pfnReallocation(cb->pUserData, nullptr, 64u, 8u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 8u, 0u);
    FillPattern(ptr, 64u, 0x11u);

    // Grow 64 B (align 8) -> 512 B (align 64) -> 80 KiB (align 4096).
    ptr = cb->pfnReallocation(cb->pUserData, ptr, 512u, 64u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 64u, 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 64u, 0x11u));
    FillPattern(ptr, 512u, 0x22u);

    constexpr size_t kLargeBytes = 80u * 1024u;
    ptr                          = cb->pfnReallocation(cb->pUserData, ptr, kLargeBytes, 4096u, VK_SYSTEM_ALLOCATION_SCOPE_CACHE);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 4096u, 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 512u, 0x22u));
    FillPattern(ptr, kLargeBytes, 0x33u);

    // Shrink 80 KiB -> 128 B (align 256) -> 16 B (align 16).
    ptr = cb->pfnReallocation(cb->pUserData, ptr, 128u, 256u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 256u, 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 128u, 0x33u));

    ptr = cb->pfnReallocation(cb->pUserData, ptr, 16u, 16u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % 16u, 0u);
    EXPECT_TRUE(VerifyPattern(ptr, 16u, 0x33u));

    // Realloc(validPtr, 0, align) frees validPtr and returns nullptr.
    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, ptr, 0u, 16u, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT), nullptr);

    // Invalid alignment or OOM overflow must return nullptr AND keep pOriginal intact and freeable.
    constexpr size_t kOrigSize = 4096u;
    void            *orig      = cb->pfnAllocation(cb->pUserData, kOrigSize, 64u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
    ASSERT_NE(orig, nullptr);
    FillPattern(orig, kOrigSize, 0x7Au);

    constexpr std::array<size_t, 5> kBadAligns = {0u, 3u, 6u, 24u, 48u};
    for (const size_t badAlign : kBadAligns) {
        EXPECT_EQ(cb->pfnReallocation(cb->pUserData, orig, 8192u, badAlign, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE), nullptr)
            << "badAlign=" << badAlign;
        EXPECT_TRUE(VerifyPattern(orig, kOrigSize, 0x7Au)) << "pOriginal corrupted after badAlign=" << badAlign;
    }

    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, orig, SIZE_MAX, 64u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE), nullptr);
    EXPECT_TRUE(VerifyPattern(orig, kOrigSize, 0x7Au));
    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, orig, SIZE_MAX - 1u, 4096u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE), nullptr);
    EXPECT_TRUE(VerifyPattern(orig, kOrigSize, 0x7Au));

    // Original pointer remains live and usable for valid realloc/free after failed attempts.
    void *recovered = cb->pfnReallocation(cb->pUserData, orig, 8192u, 128u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
    ASSERT_NE(recovered, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(recovered) % 128u, 0u);
    EXPECT_TRUE(VerifyPattern(recovered, kOrigSize, 0x7Au));
    cb->pfnFree(cb->pUserData, recovered);
}

TEST(VulkanMemoryTest, MultithreadedHostCallbackStressAcrossScopes)
{
    const VkAllocationCallbacks *cb = GetVulkanAllocationCallbacks();
    ASSERT_NE(cb, nullptr);

    constexpr std::array<VkSystemAllocationScope, 5> kScopes = {
        VK_SYSTEM_ALLOCATION_SCOPE_COMMAND,
        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT,
        VK_SYSTEM_ALLOCATION_SCOPE_CACHE,
        VK_SYSTEM_ALLOCATION_SCOPE_DEVICE,
        VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE,
    };
    constexpr std::array<size_t, 5> kAligns = {8u, 32u, 64u, 256u, 4096u};

    constexpr uint32_t       kThreadCount = 8u;
    std::latch               start(1);
    std::atomic<uint32_t>    failures{0u};
    std::vector<std::thread> workers;
    workers.reserve(kThreadCount);

    for (uint32_t t = 0; t < kThreadCount; ++t) {
        workers.emplace_back([&, t]() {
            start.wait();
            for (uint32_t iter = 0; iter < 160u; ++iter) {
                const auto   scope  = kScopes[(t + iter) % kScopes.size()];
                const size_t align1 = kAligns[iter % kAligns.size()];
                const size_t align2 = kAligns[(iter + 2u) % kAligns.size()];
                const size_t size1  = (iter % 16u == 0u) ? (72u * 1024u) : (32u + (iter % 64u) * 64u);
                const size_t size2  = (iter % 8u == 0u) ? (96u * 1024u) : (128u + ((iter + 3u) % 32u) * 32u);
                const auto   seed   = static_cast<uint8_t>((t * 13u + iter) & 0xFFu);

                void *p = cb->pfnAllocation(cb->pUserData, size1, align1, scope);
                if (p == nullptr || (reinterpret_cast<uintptr_t>(p) % align1) != 0u) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    cb->pfnFree(cb->pUserData, p);
                    continue;
                }
                FillPattern(p, size1, seed);

                void *p2 = cb->pfnReallocation(cb->pUserData, p, size2, align2, scope);
                if (p2 == nullptr || (reinterpret_cast<uintptr_t>(p2) % align2) != 0u) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    cb->pfnFree(cb->pUserData, p2 != nullptr ? p2 : p);
                    continue;
                }
                const size_t checkBytes = size1 < size2 ? size1 : size2;
                if (!VerifyPattern(p2, checkBytes, seed)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }

                if ((iter % 3u) == 0u) {
                    void *z = cb->pfnReallocation(cb->pUserData, p2, 0u, align2, scope);
                    if (z != nullptr) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                        cb->pfnFree(cb->pUserData, z);
                    }
                } else {
                    cb->pfnFree(cb->pUserData, p2);
                }
            }
            ThreadMemoryContext::FlushCurrentThread();
        });
    }

    start.count_down();
    for (auto &w : workers) {
        w.join();
    }

    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0u);
}

TEST(VulkanMemoryTest, HostAllocationsAttributeToAuroraRHITag)
{
    const VkAllocationCallbacks *cb = GetVulkanAllocationCallbacks();
    ASSERT_NE(cb, nullptr);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats rhiBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRHI, rhiBefore));
#endif

    constexpr size_t kSizeA = 128u * 1024u;
    constexpr size_t kSizeB = 64u * 1024u;
    constexpr size_t kGrowA = 256u * 1024u;

    void *a = cb->pfnAllocation(cb->pUserData, kSizeA, 64u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
    void *b = cb->pfnAllocation(cb->pUserData, kSizeB, 4096u, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    FillPattern(a, kSizeA, 0x41u);
    FillPattern(b, kSizeB, 0x42u);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats rhiLive{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRHI, rhiLive));
    EXPECT_GE(rhiLive.liveBytes, rhiBefore.liveBytes + kSizeA + kSizeB);
    EXPECT_GE(rhiLive.allocCount, rhiBefore.allocCount + 2u);
#endif

    a = cb->pfnReallocation(cb->pUserData, a, kGrowA, 128u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(a) % 128u, 0u);
    EXPECT_TRUE(VerifyPattern(a, kSizeA, 0x41u));

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    MemoryManager::TickFrame();
    SkyMemBucketStats rhiGrown{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRHI, rhiGrown));
    EXPECT_GE(rhiGrown.liveBytes, rhiBefore.liveBytes + kGrowA + kSizeB);
#endif

    EXPECT_EQ(cb->pfnReallocation(cb->pUserData, a, 0u, 128u, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE), nullptr);
    cb->pfnFree(cb->pUserData, b);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats rhiAfter{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRHI, rhiAfter));
    EXPECT_EQ(rhiAfter.liveBytes, rhiBefore.liveBytes);
    EXPECT_GE(rhiAfter.freeCount, rhiBefore.freeCount + 2u);
#endif
}

#endif // !SKY_PLATFORM_IOS

TEST(VulkanMemoryTest, RdgPlannersSteadyStateUnwindScratchAndAvoidChunkGrowth)
{
    MemDummyDevice                             device;
    const FrozenFrameGraph                     graph = BuildDeferredTestGraph(device);
    const std::vector<TransientAllocationItem> items = BuildTransientWorkload();

    RenderPassMergePolicy policy;
    policy.allowPassClustering             = true;
    policy.allowSubpassMerge               = true;
    policy.allowInputAttachments           = true;
    policy.allowDepthInputAttachment       = true;
    policy.allowIndependentOutputRemapping = true;
    policy.supportsMemoryless              = true;

    const TransientHeapPlanOptions heapOptions{.maxBlockBytes = 64ull * 1024ull * 1024ull, .requireAliasing = true};

    // Warmup planners and thread scratch chunks before capturing steady-state baseline.
    for (int i = 0; i < 10; ++i) {
        const auto analyzed = AnalyzeFrameGraph(graph);
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        const auto rpPlan = PlanRenderPasses(graph.GetData(), std::get<FrameGraphAnalysis>(analyzed), policy);
        ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(rpPlan));
        const auto heapPlan = PlanTransientHeaps(items, heapOptions);
        EXPECT_FALSE(heapPlan.heaps.empty());
    }

    auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
#endif

    for (int iter = 0; iter < 120; ++iter) {
        const auto analyzed = AnalyzeFrameGraph(graph);
        ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

        const auto rpPlan = PlanRenderPasses(graph.GetData(), std::get<FrameGraphAnalysis>(analyzed), policy);
        ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(rpPlan));
        EXPECT_EQ(std::get<RenderPassPlan>(rpPlan).renderPasses.size(), 1u);
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

        const auto heapPlan = PlanTransientHeaps(items, heapOptions);
        EXPECT_FALSE(heapPlan.heaps.empty());
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 128u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 128u * 1024u);
#endif

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING && defined(SKY_OVERRIDE_GLOBAL_NEW) && SKY_OVERRIDE_GLOBAL_NEW && !SKY_HAS_ASAN
    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats rdgBefore{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRDG, rdgBefore));

    {
        std::vector<FrameGraphAnalysis> retainedAnalyses;
        std::vector<RenderPassPlan>     retainedPassPlans;
        std::vector<TransientHeapPlan>  retainedHeapPlans;
        retainedAnalyses.reserve(16u);
        retainedPassPlans.reserve(16u);
        retainedHeapPlans.reserve(16u);

        for (int i = 0; i < 16; ++i) {
            auto analyzed = AnalyzeFrameGraph(graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analyzed));
            auto &analysis = retainedAnalyses.emplace_back(std::move(std::get<FrameGraphAnalysis>(analyzed)));
            auto  rpPlan   = PlanRenderPasses(graph.GetData(), analysis, policy);
            ASSERT_TRUE(std::holds_alternative<RenderPassPlan>(rpPlan));
            retainedPassPlans.emplace_back(std::move(std::get<RenderPassPlan>(rpPlan)));
            retainedHeapPlans.emplace_back(PlanTransientHeaps(items, heapOptions));
        }

        MemoryManager::TickFrame();
        SkyMemBucketStats rdgDuring{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRDG, rdgDuring));
        EXPECT_GT(rdgDuring.allocCount, rdgBefore.allocCount);
        EXPECT_GT(rdgDuring.liveBytes, rdgBefore.liveBytes);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();
    SkyMemBucketStats rdgAfter{};
    ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::AuroraRDG, rdgAfter));
    EXPECT_EQ(rdgAfter.liveBytes, rdgBefore.liveBytes);
#endif
}

TEST(VulkanMemoryTest, DispatchParallelBatchSetsAuroraRHITagAndRewindsPerFragmentScratch)
{
    struct DummyPlan {
        uint32_t value = 1u;
    };
    struct DummyProfile {
        uint32_t mode = 0u;
    };
    using TestBatch = FrameEncodingBatch<DummyPlan, uint32_t, DummyProfile>;

    // Single-worker pool guarantees sequential fragment execution on the same thread to prove per-fragment rewind.
    {
        ThreadPool pool(1u, [](uint32_t idx) -> ThreadContext * {
            return new FrameEncodeWorker(idx);
        });

        auto               batch = std::make_unique<TestBatch>();
        std::promise<void> completed;
        auto               doneFuture = completed.get_future();

        std::atomic<uint32_t> nonZeroScratchBeforeFragment{0u};
        std::atomic<uint32_t> wrongTagCount{0u};

        const auto err = DispatchParallelBatch(
            pool,
            16u,
            batch,
            8u,
            [&]() {
                completed.set_value();
            },
            "budget",
            "reject",
            [&](TestBatch &b, uint32_t item, uint32_t workerIndex) -> bool {
                EXPECT_EQ(workerIndex, 0u);
#if SKY_USE_CUSTOM_MEMORY
                if (SkyMem_CurrentTag() != static_cast<uint8_t>(MemoryTag::AuroraRHI)) {
                    wrongTagCount.fetch_add(1u, std::memory_order_relaxed);
                }
#endif
                auto &tctx = ThreadMemoryContext::Current();
                if (tctx.scratchBanks[0].GetUsedBytes() != 0u) {
                    nonZeroScratchBeforeFragment.fetch_add(1u, std::memory_order_relaxed);
                }
                // Deliberately allocate without a nested ScratchScope; DispatchParallelBatch must rewind per fragment.
                void *raw = tctx.scratchBanks[0].Allocate(2048u, 64u);
                if (raw == nullptr) {
                    return false;
                }
                FillPattern(raw, 2048u, static_cast<uint8_t>(item + 1u));
                b.fragments[item] = item * 11u + 3u;
                return VerifyPattern(raw, 2048u, static_cast<uint8_t>(item + 1u));
            });

        ASSERT_FALSE(err.has_value());
        doneFuture.wait();
        pool.WaitIdle();

        EXPECT_TRUE(batch->done.load(std::memory_order_acquire));
        EXPECT_EQ(nonZeroScratchBeforeFragment.load(std::memory_order_relaxed), 0u);
        EXPECT_EQ(wrongTagCount.load(std::memory_order_relaxed), 0u);
        for (uint32_t i = 0; i < 8u; ++i) {
            EXPECT_FALSE(batch->errors[i].has_value());
            EXPECT_EQ(batch->fragments[i], i * 11u + 3u);
        }

        // Verify worker scratch banks remain rewound after batch completion.
        std::atomic<size_t> bank0After{1u};
        std::atomic<size_t> bank1After{1u};
        pool.Dispatch([&](ThreadContext &) {
            const auto &tctx = ThreadMemoryContext::Current();
            bank0After.store(tctx.scratchBanks[0].GetUsedBytes(), std::memory_order_relaxed);
            bank1After.store(tctx.scratchBanks[1].GetUsedBytes(), std::memory_order_relaxed);
        }).wait();
        EXPECT_EQ(bank0After.load(), 0u);
        EXPECT_EQ(bank1After.load(), 0u);
    }

    // Multi-worker pool (4 threads) executes 64 parallel fragments with tag scope + scratch rewind + error path.
    {
        ThreadPool pool(4u, [](uint32_t idx) -> ThreadContext * {
            return new FrameEncodeWorker(idx);
        });

        constexpr size_t   kItemCount = 64u;
        auto               batch      = std::make_unique<TestBatch>();
        std::promise<void> completed;
        auto               doneFuture = completed.get_future();

        std::atomic<uint32_t> wrongTagCount{0u};
        std::atomic<uint32_t> nonZeroScratchCount{0u};
        std::atomic<uint32_t> executedCount{0u};

        const auto err = DispatchParallelBatch(
            pool,
            128u,
            batch,
            kItemCount,
            [&]() {
                completed.set_value();
            },
            "budget",
            "reject",
            [&](TestBatch &b, uint32_t item, uint32_t workerIndex) -> bool {
                if (workerIndex >= 4u) {
                    return false;
                }
#if SKY_USE_CUSTOM_MEMORY
                if (SkyMem_CurrentTag() != static_cast<uint8_t>(MemoryTag::AuroraRHI)) {
                    wrongTagCount.fetch_add(1u, std::memory_order_relaxed);
                }
#endif
                auto &tctx = ThreadMemoryContext::Current();
                if (tctx.scratchBanks[0].GetUsedBytes() != 0u || tctx.scratchBanks[1].GetUsedBytes() != 0u) {
                    nonZeroScratchCount.fetch_add(1u, std::memory_order_relaxed);
                }

                void *tmp = tctx.scratchBanks[0].Allocate(4096u, 64u);
                if (tmp == nullptr) {
                    return false;
                }
                FillPattern(tmp, 4096u, static_cast<uint8_t>(item & 0xFFu));

                ScratchScope nested = AcquireScratch(&tctx.scratchBanks[0]);
                void        *tmp2   = nested.Allocate(1024u, 32u);
                if (tmp2 == nullptr) {
                    return false;
                }
                FillPattern(tmp2, 1024u, static_cast<uint8_t>((item + 5u) & 0xFFu));

                executedCount.fetch_add(1u, std::memory_order_relaxed);
                if (item == 13u) {
                    // Failure return must still unwind per-fragment scratch cleanly.
                    return false;
                }
                b.fragments[item] = item * 5u + 1u;
                return VerifyPattern(tmp, 4096u, static_cast<uint8_t>(item & 0xFFu)) &&
                       VerifyPattern(tmp2, 1024u, static_cast<uint8_t>((item + 5u) & 0xFFu));
            });

        ASSERT_FALSE(err.has_value());
        doneFuture.wait();
        pool.WaitIdle();

        EXPECT_EQ(executedCount.load(std::memory_order_relaxed), kItemCount);
        EXPECT_EQ(wrongTagCount.load(std::memory_order_relaxed), 0u);
        EXPECT_EQ(nonZeroScratchCount.load(std::memory_order_relaxed), 0u);
        ASSERT_TRUE(batch->errors[13u].has_value());
        EXPECT_EQ(batch->errors[13u]->code, FrameErrorCode::ENCODE_FAILED);
        for (uint32_t i = 0; i < kItemCount; ++i) {
            if (i != 13u) {
                EXPECT_FALSE(batch->errors[i].has_value());
                EXPECT_EQ(batch->fragments[i], i * 5u + 1u);
            }
        }

        // Over-budget and empty-batch edge cases.
        auto       overBatch = std::make_unique<TestBatch>();
        const auto overErr   = DispatchParallelBatch(
            pool,
            4u,
            overBatch,
            5u,
            {},
            "budget",
            "reject",
            [](TestBatch &, uint32_t, uint32_t) -> bool {
                return true;
            });
        ASSERT_TRUE(overErr.has_value());
        EXPECT_EQ(overErr->code, FrameErrorCode::OUT_OF_MEMORY);

        auto       emptyBatch = std::make_unique<TestBatch>();
        const auto emptyErr   = DispatchParallelBatch(
            pool,
            4u,
            emptyBatch,
            0u,
            {},
            "budget",
            "reject",
            [](TestBatch &, uint32_t, uint32_t) -> bool {
                return true;
            });
        EXPECT_FALSE(emptyErr.has_value());
        EXPECT_TRUE(emptyBatch->done.load(std::memory_order_acquire));
    }
}
