//
// Aurora barrier end-to-end tests via CommandBuffer::PipelineBarrier.
//

#include "AuroraTestHelper.h"

#include <aurora/rhi/Barrier.h>
#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Encoder.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/SubmitInfo.h>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

namespace {

    CounterPtr<Image> MakeTransferImage(Device *device, uint32_t w, uint32_t h)
    {
        Image::Descriptor d = {};
        d.imageType         = ImageType::IMAGE_2D;
        d.format            = PixelFormat::RGBA8_UNORM;
        d.extent            = {w, h, 1};
        d.mipLevels         = 1;
        d.arrayLayers       = 1;
        d.samples           = SampleCount::X1;
        d.usage             = ImageUsageFlagBit::TRANSFER_DST | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
        d.memory            = MemoryType::GPU_ONLY;
        return CounterPtr<Image>(device->CreateImage(d));
    }

    CounterPtr<Buffer> MakeTransferBuffer(Device *device, uint64_t size, BufferUsageFlags usage, MemoryType memory)
    {
        Buffer::Descriptor d = {};
        d.size               = size;
        d.usage              = usage;
        d.memory             = memory;
        return CounterPtr<Buffer>(device->CreateBuffer(d));
    }

    BarrierInfo MakeImageTransition(Image             *img,
                                    AccessFlags        srcAccess,
                                    AccessFlags        dstAccess,
                                    PipelineStageFlags srcStage,
                                    PipelineStageFlags dstStage)
    {
        ImageBarrierInfo ib{};
        ib.image               = img;
        ib.srcAccess           = srcAccess;
        ib.dstAccess           = dstAccess;
        ib.oldLayout           = InferLayoutForAccess(srcAccess);
        ib.newLayout           = InferLayoutForAccess(dstAccess);
        ib.subRange.aspectMask = AspectFlagBit::COLOR_BIT;

        BarrierInfo info{};
        info.srcStage = srcStage;
        info.dstStage = dstStage;
        info.imageBarriers.push_back(ib);
        return info;
    }

} // namespace

using BarrierTestVulkan = AuroraVulkanTest;

TEST_F(BarrierTestVulkan, ImageTransitionBeforeBlitCopy)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    constexpr uint32_t kExtent = 32;
    constexpr uint64_t kBytes  = kExtent * kExtent * 4;
    auto               image   = MakeTransferImage(device, kExtent, kExtent);
    auto               staging = MakeTransferBuffer(device, kBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
    ASSERT_NE(image.Get(), nullptr);
    ASSERT_NE(staging.Get(), nullptr);

    auto  pool   = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto  fence  = MakeFence(device);
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);
    auto *cmdBuf = pool->Allocate();

    cmdBuf->Begin();
    {
        BarrierInfo pre = MakeImageTransition(image.Get(), AccessFlagBit::NONE, AccessFlagBit::COPY_DST, PipelineStageBit::TOP,
                                              PipelineStageBit::TRANSFER);
        cmdBuf->PipelineBarrier(pre);

        auto enc = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(enc, nullptr);
        BufferImageCopy region{};
        region.subRange.level      = 0;
        region.subRange.baseLayer  = 0;
        region.subRange.layers     = 1;
        region.subRange.aspectMask = AspectFlagBit::COLOR_BIT;
        region.imageOffset         = {0, 0, 0};
        region.imageExtent         = {kExtent, kExtent, 1};
        enc->CopyBufferToImage(staging.Get(), image.Get(), {region});

        BarrierInfo post = MakeImageTransition(image.Get(), AccessFlagBit::COPY_DST, AccessFlagBit::SRV, PipelineStageBit::TRANSFER,
                                               PipelineStageBit::FRAGMENT_SHADER);
        cmdBuf->PipelineBarrier(post);
    }
    cmdBuf->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmdBuf);
    s.fence = fence.Get();
    queue->Submit(s);

    EXPECT_TRUE(fence->WaitFor(5'000'000'000ULL));
}

TEST_F(BarrierTestVulkan, MemoryBarrierBetweenComputeDispatches)
{
    auto *device = GetDevice();
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);

    auto  pool   = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto  fence  = MakeFence(device);
    auto *cmdBuf = pool->Allocate();

    cmdBuf->Begin();
    {
        // Exercise standalone memory barrier emission without an active encoder.
        BarrierInfo info{};
        info.srcStage = PipelineStageBit::COMPUTE_SHADER;
        info.dstStage = PipelineStageBit::COMPUTE_SHADER;
        MemoryBarrierInfo mb{};
        mb.srcAccess = AccessFlagBit::UAV;
        mb.dstAccess = AccessFlagBit::UAV;
        info.memoryBarriers.push_back(mb);
        cmdBuf->PipelineBarrier(info);
    }
    cmdBuf->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmdBuf);
    s.fence = fence.Get();
    queue->Submit(s);

    EXPECT_TRUE(fence->WaitFor(5'000'000'000ULL));
}

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
using BarrierTestMetal = AuroraMetalTest;

TEST_F(BarrierTestMetal, BarrierBeforeBlitEncoderFlushesOnBegin)
{
    // On Metal, PipelineBarrier issued before an encoder is queued and flushed on encoder begin.
    auto *device = GetDevice();
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);

    constexpr uint32_t kExtent = 32;
    constexpr uint64_t kBytes  = kExtent * kExtent * 4;
    auto               image   = MakeTransferImage(device, kExtent, kExtent);
    auto               staging = MakeTransferBuffer(device, kBytes, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
    ASSERT_NE(image.Get(), nullptr);
    ASSERT_NE(staging.Get(), nullptr);

    auto  pool   = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto  fence  = MakeFence(device);
    auto *cmdBuf = pool->Allocate();

    cmdBuf->Begin();
    {
        BarrierInfo pre = MakeImageTransition(image.Get(), AccessFlagBit::NONE, AccessFlagBit::COPY_DST, PipelineStageBit::TOP,
                                              PipelineStageBit::TRANSFER);
        cmdBuf->PipelineBarrier(pre);

        auto enc = cmdBuf->CreateBlitEncoder();
        ASSERT_NE(enc, nullptr);
        BufferImageCopy region{};
        region.subRange.level      = 0;
        region.subRange.baseLayer  = 0;
        region.subRange.layers     = 1;
        region.subRange.aspectMask = AspectFlagBit::COLOR_BIT;
        region.imageOffset         = {0, 0, 0};
        region.imageExtent         = {kExtent, kExtent, 1};
        enc->CopyBufferToImage(staging.Get(), image.Get(), {region});
    }
    cmdBuf->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmdBuf);
    s.fence = fence.Get();
    queue->Submit(s);

    EXPECT_TRUE(fence->WaitFor(5'000'000'000ULL));
}
#endif
