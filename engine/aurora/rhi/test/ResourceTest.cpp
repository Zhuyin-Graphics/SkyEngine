//
// Created on 2026/04/01.
//

#include "AuroraTestHelper.h"

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
using ResourceTestMetal = AuroraMetalTest;
#endif
#if defined(SKY_PLATFORM_WINDOWS)
using ResourceTestD3D12 = AuroraD3D12Test;
#endif

// ---------------------------------------------------------------------------
// Vulkan
// ---------------------------------------------------------------------------
using ResourceTestVulkan = AuroraVulkanTest;

static void ConfigureSamplerAnisotropy(Device *device, Sampler::Descriptor &desc)
{
    const auto &capability = device->GetCapability();
    desc.maxAnisotropy = capability.anisotropyEnable ? 16.f : 1.f;
    desc.anisotropyEnable = capability.anisotropyEnable;
}

static void VerifyUnifiedBindlessLifecycle(Device *device)
{
    ASSERT_NE(device, nullptr);
    const auto &caps = device->GetCapability();
    if (caps.bindlessCapability == BindlessCapability::NONE) {
        GTEST_SKIP() << "Device does not advertise unified bindless support";
    }
    EXPECT_GT(caps.maxBindlessResources, 0u);
    EXPECT_GT(caps.maxBindlessSamplers, 0u);

    Image::Descriptor sampledDesc{};
    sampledDesc.imageType = ImageType::IMAGE_2D;
    sampledDesc.format    = PixelFormat::RGBA8_UNORM;
    sampledDesc.extent    = {64, 64, 1};
    sampledDesc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    sampledDesc.memory    = MemoryType::GPU_ONLY;
    CounterPtr<Image> sampledImg(device->CreateImage(sampledDesc));
    ASSERT_NE(sampledImg, nullptr);

    Image::Descriptor storageDesc{};
    storageDesc.imageType = ImageType::IMAGE_2D;
    storageDesc.format    = PixelFormat::RGBA8_UNORM;
    storageDesc.extent    = {64, 64, 1};
    storageDesc.usage     = ImageUsageFlagBit::STORAGE | ImageUsageFlagBit::SAMPLED;
    storageDesc.memory    = MemoryType::GPU_ONLY;
    CounterPtr<Image> storageImg(device->CreateImage(storageDesc));
    ASSERT_NE(storageImg, nullptr);

    Buffer::Descriptor storageBufDesc{};
    storageBufDesc.size   = 1024;
    storageBufDesc.usage  = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    storageBufDesc.memory = MemoryType::GPU_ONLY;
    CounterPtr<Buffer> storageBuf(device->CreateBuffer(storageBufDesc));
    ASSERT_NE(storageBuf, nullptr);

    Buffer::Descriptor transferOnlyDesc{};
    transferOnlyDesc.size   = 256;
    transferOnlyDesc.usage  = BufferUsageFlagBit::TRANSFER_DST;
    transferOnlyDesc.memory = MemoryType::GPU_ONLY;
    CounterPtr<Buffer> transferOnlyBuf(device->CreateBuffer(transferOnlyDesc));
    ASSERT_NE(transferOnlyBuf, nullptr);

    Sampler::Descriptor smpDesc{};
    ConfigureSamplerAnisotropy(device, smpDesc);
    CounterPtr<Sampler> sampler(device->CreateSampler(smpDesc));
    ASSERT_NE(sampler, nullptr);

    // Wrong usage / kind rejected explicitly.
    const auto badImgKind = device->RegisterBindlessImage(sampledImg.Get(), BindlessResourceKind::STORAGE_IMAGE);
    ASSERT_TRUE(std::holds_alternative<FrameError>(badImgKind));
    EXPECT_EQ(std::get<FrameError>(badImgKind).code, FrameErrorCode::INVALID_ARGUMENT);

    const auto badBufUsage = device->RegisterBindlessBuffer(transferOnlyBuf.Get(), BindlessResourceKind::STORAGE_BUFFER);
    ASSERT_TRUE(std::holds_alternative<FrameError>(badBufUsage));
    EXPECT_EQ(std::get<FrameError>(badBufUsage).code, FrameErrorCode::INVALID_ARGUMENT);

    // Valid registrations across image, storage image, storage buffer, and sampler.
    const auto rSampled = device->RegisterBindlessImage(sampledImg.Get(), BindlessResourceKind::SAMPLED_IMAGE);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(rSampled));
    const auto hSampled = std::get<BindlessHandle>(rSampled);
    EXPECT_TRUE(hSampled.IsValid());
    EXPECT_EQ(hSampled.kind, BindlessResourceKind::SAMPLED_IMAGE);

    const auto rStorageImg = device->RegisterBindlessImage(storageImg.Get(), BindlessResourceKind::STORAGE_IMAGE);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(rStorageImg));
    const auto hStorageImg = std::get<BindlessHandle>(rStorageImg);
    EXPECT_EQ(hStorageImg.kind, BindlessResourceKind::STORAGE_IMAGE);

    const auto rStorageBuf = device->RegisterBindlessBuffer(storageBuf.Get(), BindlessResourceKind::STORAGE_BUFFER, 0u, 512u);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(rStorageBuf));
    const auto hStorageBuf = std::get<BindlessHandle>(rStorageBuf);
    EXPECT_EQ(hStorageBuf.kind, BindlessResourceKind::STORAGE_BUFFER);

    const auto rSampler = device->RegisterBindlessSampler(sampler.Get());
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(rSampler));
    const auto hSampler = std::get<BindlessHandle>(rSampler);
    EXPECT_EQ(hSampler.kind, BindlessResourceKind::SAMPLER);

    // Tampered kind or double-unregister fails closed; re-registration increments generation.
    auto tampered = hSampled;
    tampered.kind = BindlessResourceKind::STORAGE_BUFFER;
    EXPECT_TRUE(std::holds_alternative<FrameError>(device->UnregisterBindless(tampered)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(device->UnregisterBindless(hSampled)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(device->UnregisterBindless(hSampled)));

    const auto rReused = device->RegisterBindlessImage(sampledImg.Get(), BindlessResourceKind::SAMPLED_IMAGE);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(rReused));
    const auto hReused = std::get<BindlessHandle>(rReused);
    EXPECT_EQ(hReused.index, hSampled.index);
    EXPECT_EQ(hReused.generation, hSampled.generation + 1u);

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(device->UnregisterBindless(hReused)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(device->UnregisterBindless(hStorageImg)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(device->UnregisterBindless(hStorageBuf)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(device->UnregisterBindless(hSampler)));
}

TEST_F(ResourceTestVulkan, CreateBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 1024;
    desc.usage  = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    ASSERT_NE(buffer, nullptr);
    CounterPtr<Buffer> guard(buffer);
}

TEST_F(ResourceTestVulkan, CreateBufferZeroSize)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 0;
    desc.usage  = BufferUsageFlagBit::VERTEX;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    EXPECT_EQ(buffer, nullptr);
}

TEST_F(ResourceTestVulkan, CreateBufferCpuVisible)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 256;
    desc.usage  = BufferUsageFlagBit::UNIFORM;
    desc.memory = MemoryType::CPU_TO_GPU;

    auto *buffer = device->CreateBuffer(desc);
    ASSERT_NE(buffer, nullptr);
    CounterPtr<Buffer> guard(buffer);
}

TEST_F(ResourceTestVulkan, CreateImage2D)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor desc = {};
    desc.imageType   = ImageType::IMAGE_2D;
    desc.format      = PixelFormat::RGBA8_UNORM;
    desc.extent      = {256, 256, 1};
    desc.mipLevels   = 1;
    desc.arrayLayers = 1;
    desc.samples     = SampleCount::X1;
    desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    desc.memory      = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestVulkan, CreateImageDepthStencil)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    bool useD24S8 = device->GetFormatFeatureFlags(PixelFormat::D24_S8).TestBit(PixelFormatFeatureFlagBit::DEPTH_STENCIL);

    Image::Descriptor desc = {};
    desc.imageType = ImageType::IMAGE_2D;
    desc.format    = useD24S8 ? PixelFormat::D24_S8 : PixelFormat::D32_S8;
    desc.extent    = {512, 512, 1};
    desc.usage     = ImageUsageFlagBit::DEPTH_STENCIL;
    desc.memory    = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestVulkan, CreateImageMipmapped)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor desc = {};
    desc.imageType = ImageType::IMAGE_2D;
    desc.format    = PixelFormat::RGBA8_SRGB;
    desc.extent    = {512, 512, 1};
    desc.mipLevels = 10;
    desc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    desc.memory    = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestVulkan, CreateSampler)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Sampler::Descriptor desc = {};
    desc.magFilter    = Filter::LINEAR;
    desc.minFilter    = Filter::LINEAR;
    desc.mipmapMode   = MipFilter::LINEAR;
    desc.addressModeU = WrapMode::REPEAT;
    desc.addressModeV = WrapMode::REPEAT;
    desc.addressModeW = WrapMode::REPEAT;
    desc.minLod       = 0.f;
    desc.maxLod       = 12.f;
    ConfigureSamplerAnisotropy(device, desc);

    auto *sampler = device->CreateSampler(desc);
    ASSERT_NE(sampler, nullptr);
    CounterPtr<Sampler> guard(sampler);
}

TEST_F(ResourceTestVulkan, CreateSamplerNearest)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Sampler::Descriptor desc = {};
    desc.magFilter    = Filter::NEAREST;
    desc.minFilter    = Filter::NEAREST;
    desc.mipmapMode   = MipFilter::NEAREST;
    desc.addressModeU = WrapMode::CLAMP_TO_EDGE;
    desc.addressModeV = WrapMode::CLAMP_TO_EDGE;
    desc.addressModeW = WrapMode::CLAMP_TO_EDGE;

    auto *sampler = device->CreateSampler(desc);
    ASSERT_NE(sampler, nullptr);
    CounterPtr<Sampler> guard(sampler);
}

TEST_F(ResourceTestVulkan, UnifiedBindlessHandleLifecycle)
{
    VerifyUnifiedBindlessLifecycle(GetDevice());
}

TEST(ResourceTestVulkanDescriptorHeap, LiveDescriptorHeapAndIndexHeapBindlessLifecycle)
{
    Instance::Descriptor desc{};
    desc.appName            = "AuroraDescriptorHeapTest";
    desc.engineName         = "SkyEngine";
    desc.enableDebugLayer   = false;
    desc.api                = API::VULKAN;
    desc.vulkan.bindingMode = VulkanBindingMode::AUTO;
    Instance::Get()->Init(desc);
    Device *device = Instance::Get()->GetDevice();
    ASSERT_NE(device, nullptr);
    const auto &caps = device->GetCapability();
    if (caps.bindlessCapability == BindlessCapability::INDEX_HEAP) {
        DescriptorHeap::Descriptor heapDesc{};
        heapDesc.maxTextures = 16;
        heapDesc.maxBuffers  = 16;
        heapDesc.maxSamplers = 8;
        CounterPtr<DescriptorHeap> heap(device->CreateDescriptorHeap(heapDesc));
        ASSERT_NE(heap, nullptr);
        const auto alloc = heap->Allocate({4, 4, 2});
        EXPECT_EQ(alloc.texCount, 4u);
        EXPECT_EQ(alloc.bufCount, 4u);
        EXPECT_EQ(alloc.smpCount, 2u);
    }
    VerifyUnifiedBindlessLifecycle(device);
    Instance::Destroy();
}

// ---------------------------------------------------------------------------
// D3D12
// ---------------------------------------------------------------------------
#if defined(SKY_PLATFORM_WINDOWS)
TEST_F(ResourceTestD3D12, CreateBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 1024;
    desc.usage  = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    ASSERT_NE(buffer, nullptr);
    CounterPtr<Buffer> guard(buffer);
}

TEST_F(ResourceTestD3D12, CreateBufferZeroSize)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 0;
    desc.usage  = BufferUsageFlagBit::VERTEX;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    EXPECT_EQ(buffer, nullptr);
}

TEST_F(ResourceTestD3D12, CreateImage2D)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor desc = {};
    desc.imageType   = ImageType::IMAGE_2D;
    desc.format      = PixelFormat::RGBA8_UNORM;
    desc.extent      = {256, 256, 1};
    desc.mipLevels   = 1;
    desc.arrayLayers = 1;
    desc.samples     = SampleCount::X1;
    desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    desc.memory      = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestD3D12, CreateSampler)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Sampler::Descriptor desc = {};
    desc.magFilter         = Filter::LINEAR;
    desc.minFilter         = Filter::LINEAR;
    desc.mipmapMode        = MipFilter::LINEAR;
    desc.addressModeU      = WrapMode::REPEAT;
    desc.addressModeV      = WrapMode::REPEAT;
    desc.addressModeW      = WrapMode::REPEAT;
    ConfigureSamplerAnisotropy(device, desc);

    auto *sampler = device->CreateSampler(desc);
    ASSERT_NE(sampler, nullptr);
    CounterPtr<Sampler> guard(sampler);
}

TEST_F(ResourceTestD3D12, UnifiedBindlessHandleLifecycle)
{
    VerifyUnifiedBindlessLifecycle(GetDevice());
}
#endif

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
TEST_F(ResourceTestMetal, CreateBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 1024;
    desc.usage  = BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    ASSERT_NE(buffer, nullptr);
    CounterPtr<Buffer> guard(buffer);
}

TEST_F(ResourceTestMetal, CreateBufferZeroSize)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor desc = {};
    desc.size   = 0;
    desc.usage  = BufferUsageFlagBit::VERTEX;
    desc.memory = MemoryType::GPU_ONLY;

    auto *buffer = device->CreateBuffer(desc);
    EXPECT_EQ(buffer, nullptr);
}

TEST_F(ResourceTestMetal, CreateImage2D)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor desc = {};
    desc.imageType   = ImageType::IMAGE_2D;
    desc.format      = PixelFormat::RGBA8_UNORM;
    desc.extent      = {256, 256, 1};
    desc.mipLevels   = 1;
    desc.arrayLayers = 1;
    desc.samples     = SampleCount::X1;
    desc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
    desc.memory      = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestMetal, CreateImageDepthStencil)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor desc = {};
    desc.imageType = ImageType::IMAGE_2D;
    desc.format    = PixelFormat::D32_S8;
    desc.extent    = {512, 512, 1};
    desc.usage     = ImageUsageFlagBit::DEPTH_STENCIL;
    desc.memory    = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(desc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> guard(image);
}

TEST_F(ResourceTestMetal, CreateSampler)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Sampler::Descriptor desc = {};
    desc.magFilter        = Filter::LINEAR;
    desc.minFilter        = Filter::LINEAR;
    desc.mipmapMode       = MipFilter::LINEAR;
    desc.addressModeU     = WrapMode::REPEAT;
    desc.addressModeV     = WrapMode::REPEAT;
    desc.addressModeW     = WrapMode::REPEAT;
    ConfigureSamplerAnisotropy(device, desc);

    auto *sampler = device->CreateSampler(desc);
    ASSERT_NE(sampler, nullptr);
    CounterPtr<Sampler> guard(sampler);
}

TEST_F(ResourceTestMetal, UnifiedBindlessHandleLifecycle)
{
    VerifyUnifiedBindlessLifecycle(GetDevice());
}
#endif
