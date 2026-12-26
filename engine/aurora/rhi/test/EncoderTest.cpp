//
// Created on 2026/04/07.
//

#include "AuroraTestHelper.h"

#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Encoder.h>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

namespace {

    std::unique_ptr<CommandPool> CreatePoolFromDevice(Device *device)
    {
        auto *pool = device->CreateCommandPool(QueueType::GRAPHICS);
        if (!pool)
            return nullptr;
        return std::unique_ptr<CommandPool>(pool);
    }

} // namespace

// ---------------------------------------------------------------------------
// Vulkan
// ---------------------------------------------------------------------------
using EncoderTestVulkan = AuroraVulkanTest;

TEST_F(EncoderTestVulkan, BlitEncoderCopyBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor srcDesc = {};
    srcDesc.size               = 512;
    srcDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
    srcDesc.memory             = MemoryType::CPU_TO_GPU;

    auto *srcBuffer = device->CreateBuffer(srcDesc);
    ASSERT_NE(srcBuffer, nullptr);
    CounterPtr<Buffer> srcGuard(srcBuffer);

    Buffer::Descriptor dstDesc = {};
    dstDesc.size               = 512;
    dstDesc.usage              = BufferUsageFlagBit::TRANSFER_DST;
    dstDesc.memory             = MemoryType::GPU_ONLY;

    auto *dstBuffer = device->CreateBuffer(dstDesc);
    ASSERT_NE(dstBuffer, nullptr);
    CounterPtr<Buffer> dstGuard(dstBuffer);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);
        encoder->CopyBuffer(srcBuffer, dstBuffer, 256, 0, 0);
    }
    cmdBuf->End();

    device->WaitIdle();
}

TEST_F(EncoderTestVulkan, BlitEncoderCopyBufferToImage)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor bufDesc = {};
    bufDesc.size               = 64 * 64 * 4;
    bufDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
    bufDesc.memory             = MemoryType::CPU_TO_GPU;

    auto *stagingBuffer = device->CreateBuffer(bufDesc);
    ASSERT_NE(stagingBuffer, nullptr);
    CounterPtr<Buffer> bufGuard(stagingBuffer);

    Image::Descriptor imgDesc = {};
    imgDesc.imageType         = ImageType::IMAGE_2D;
    imgDesc.format            = PixelFormat::RGBA8_UNORM;
    imgDesc.extent            = {64, 64, 1};
    imgDesc.mipLevels         = 1;
    imgDesc.arrayLayers       = 1;
    imgDesc.samples           = SampleCount::X1;
    imgDesc.usage             = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    imgDesc.memory            = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(imgDesc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> imgGuard(image);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);

        BufferImageCopy region    = {};
        region.bufferOffset       = 0;
        region.bufferRowLength    = 0;
        region.bufferImageHeight  = 0;
        region.subRange.level     = 0;
        region.subRange.baseLayer = 0;
        region.subRange.layers    = 1;
        region.imageOffset        = {0, 0, 0};
        region.imageExtent        = {64, 64, 1};

        encoder->CopyBufferToImage(stagingBuffer, image, {region});
    }
    cmdBuf->End();

    device->WaitIdle();
}

TEST_F(EncoderTestVulkan, BlitEncoderCopyImageToBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor imgDesc = {};
    imgDesc.imageType         = ImageType::IMAGE_2D;
    imgDesc.format            = PixelFormat::RGBA8_UNORM;
    imgDesc.extent            = {64, 64, 1};
    imgDesc.mipLevels         = 1;
    imgDesc.arrayLayers       = 1;
    imgDesc.samples           = SampleCount::X1;
    imgDesc.usage             = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
    imgDesc.memory            = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(imgDesc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> imgGuard(image);

    Buffer::Descriptor bufDesc = {};
    bufDesc.size               = 64 * 64 * 4;
    bufDesc.usage              = BufferUsageFlagBit::TRANSFER_DST;
    bufDesc.memory             = MemoryType::GPU_TO_CPU;

    auto *readbackBuffer = device->CreateBuffer(bufDesc);
    ASSERT_NE(readbackBuffer, nullptr);
    CounterPtr<Buffer> bufGuard(readbackBuffer);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);

        BufferImageCopy region    = {};
        region.bufferOffset       = 0;
        region.bufferRowLength    = 0;
        region.bufferImageHeight  = 0;
        region.subRange.level     = 0;
        region.subRange.baseLayer = 0;
        region.subRange.layers    = 1;
        region.imageOffset        = {0, 0, 0};
        region.imageExtent        = {64, 64, 1};

        encoder->CopyImageToBuffer(image, readbackBuffer, {region});
    }
    cmdBuf->End();

    device->WaitIdle();
}

// ---------------------------------------------------------------------------
// D3D12
// ---------------------------------------------------------------------------
#if defined(SKY_PLATFORM_WINDOWS)
using EncoderTestD3D12 = AuroraD3D12Test;

TEST_F(EncoderTestD3D12, BlitEncoderCopyBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor srcDesc = {};
    srcDesc.size               = 512;
    srcDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
    srcDesc.memory             = MemoryType::CPU_TO_GPU;

    auto *srcBuffer = device->CreateBuffer(srcDesc);
    ASSERT_NE(srcBuffer, nullptr);
    CounterPtr<Buffer> srcGuard(srcBuffer);

    Buffer::Descriptor dstDesc = {};
    dstDesc.size               = 512;
    dstDesc.usage              = BufferUsageFlagBit::TRANSFER_DST;
    dstDesc.memory             = MemoryType::GPU_ONLY;

    auto *dstBuffer = device->CreateBuffer(dstDesc);
    ASSERT_NE(dstBuffer, nullptr);
    CounterPtr<Buffer> dstGuard(dstBuffer);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);
        encoder->CopyBuffer(srcBuffer, dstBuffer, 256, 0, 0);
    }
    cmdBuf->End();

    device->WaitIdle();
}

TEST_F(EncoderTestD3D12, BlitEncoderCopyBufferToImage)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor bufDesc = {};
    bufDesc.size               = 64 * 64 * 4;
    bufDesc.usage              = BufferUsageFlagBit::TRANSFER_SRC;
    bufDesc.memory             = MemoryType::CPU_TO_GPU;

    auto *stagingBuffer = device->CreateBuffer(bufDesc);
    ASSERT_NE(stagingBuffer, nullptr);
    CounterPtr<Buffer> bufGuard(stagingBuffer);

    Image::Descriptor imgDesc = {};
    imgDesc.imageType         = ImageType::IMAGE_2D;
    imgDesc.format            = PixelFormat::RGBA8_UNORM;
    imgDesc.extent            = {64, 64, 1};
    imgDesc.mipLevels         = 1;
    imgDesc.arrayLayers       = 1;
    imgDesc.samples           = SampleCount::X1;
    imgDesc.usage             = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::SAMPLED;
    imgDesc.memory            = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(imgDesc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> imgGuard(image);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);

        BufferImageCopy region    = {};
        region.bufferOffset       = 0;
        region.bufferRowLength    = 0;
        region.bufferImageHeight  = 0;
        region.subRange.level     = 0;
        region.subRange.baseLayer = 0;
        region.subRange.layers    = 1;
        region.imageOffset        = {0, 0, 0};
        region.imageExtent        = {64, 64, 1};

        encoder->CopyBufferToImage(stagingBuffer, image, {region});
    }
    cmdBuf->End();

    device->WaitIdle();
}

TEST_F(EncoderTestD3D12, BlitEncoderCopyImageToBuffer)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Image::Descriptor imgDesc = {};
    imgDesc.imageType         = ImageType::IMAGE_2D;
    imgDesc.format            = PixelFormat::RGBA8_UNORM;
    imgDesc.extent            = {64, 64, 1};
    imgDesc.mipLevels         = 1;
    imgDesc.arrayLayers       = 1;
    imgDesc.samples           = SampleCount::X1;
    imgDesc.usage             = ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
    imgDesc.memory            = MemoryType::GPU_ONLY;

    auto *image = device->CreateImage(imgDesc);
    ASSERT_NE(image, nullptr);
    CounterPtr<Image> imgGuard(image);

    Buffer::Descriptor bufDesc = {};
    bufDesc.size               = 64 * 64 * 4;
    bufDesc.usage              = BufferUsageFlagBit::TRANSFER_DST;
    bufDesc.memory             = MemoryType::GPU_TO_CPU;

    auto *readbackBuffer = device->CreateBuffer(bufDesc);
    ASSERT_NE(readbackBuffer, nullptr);
    CounterPtr<Buffer> bufGuard(readbackBuffer);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);

        BufferImageCopy region    = {};
        region.bufferOffset       = 0;
        region.bufferRowLength    = 0;
        region.bufferImageHeight  = 0;
        region.subRange.level     = 0;
        region.subRange.baseLayer = 0;
        region.subRange.layers    = 1;
        region.imageOffset        = {0, 0, 0};
        region.imageExtent        = {64, 64, 1};

        encoder->CopyImageToBuffer(image, readbackBuffer, {region});
    }
    cmdBuf->End();

    device->WaitIdle();
}

TEST_F(EncoderTestD3D12, PooledSubOffsetGeometryPageCopy)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Buffer::Descriptor srcDesc{};
    srcDesc.size   = 1024;
    srcDesc.usage  = BufferUsageFlagBit::TRANSFER_SRC;
    srcDesc.memory = MemoryType::CPU_TO_GPU;
    CounterPtr<Buffer> staging(device->CreateBuffer(srcDesc));
    ASSERT_NE(staging, nullptr);

    Buffer::Descriptor vbPageDesc{};
    vbPageDesc.size   = 4096;
    vbPageDesc.usage  = BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    vbPageDesc.memory = MemoryType::GPU_ONLY;
    CounterPtr<Buffer> vertexPage(device->CreateBuffer(vbPageDesc));
    ASSERT_NE(vertexPage, nullptr);

    Buffer::Descriptor ibPageDesc{};
    ibPageDesc.size   = 2048;
    ibPageDesc.usage  = BufferUsageFlagBit::INDEX | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_DST;
    ibPageDesc.memory = MemoryType::GPU_ONLY;
    CounterPtr<Buffer> indexPage(device->CreateBuffer(ibPageDesc));
    ASSERT_NE(indexPage, nullptr);

    auto pool = CreatePoolFromDevice(device);
    ASSERT_NE(pool, nullptr);
    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    {
        auto encoder = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(encoder, nullptr);
        encoder->CopyBuffer(staging.Get(), vertexPage.Get(), 256, 0, 256);
        encoder->CopyBuffer(staging.Get(), indexPage.Get(), 128, 256, 128);
    }
    cmdBuf->End();
    device->WaitIdle();
}
#endif
