//
// Aurora RHI Submit / Queue tests (headless).
//

#include "AuroraTestHelper.h"

#include <aurora/rhi/CommandBuffer.h>
#include <aurora/rhi/Queue.h>
#include <aurora/rhi/SubmitInfo.h>

#include <thread>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

using SubmitTestVulkan = AuroraVulkanTest;

TEST_F(SubmitTestVulkan, GetGraphicsQueue)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *q = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q->GetType(), QueueType::GRAPHICS);

    EXPECT_EQ(device->GetQueue(QueueType::GRAPHICS), q);   // stable identity
}

TEST_F(SubmitTestVulkan, SubmitEmptyCmdBufWithFence)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(queue, nullptr);

    auto fence = MakeFence(device, /*createSignaled=*/false);
    ASSERT_NE(fence.Get(), nullptr);
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    ASSERT_NE(pool.get(), nullptr);

    auto *cmdBuf = pool->Allocate();
    ASSERT_NE(cmdBuf, nullptr);

    cmdBuf->Begin();
    cmdBuf->End();

    SubmitInfo submit{};
    submit.commandBuffers.push_back(cmdBuf);
    submit.fence = fence.Get();

    EXPECT_EQ(queue->TrySubmit(submit).status, QueueSubmitStatus::ACCEPTED);

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, FenceQueryNonBlockingAndWaitCompletes)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(queue, nullptr);

    auto fence = MakeFence(device);
    ASSERT_NE(fence.Get(), nullptr);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmdBuf = pool->Allocate();
    cmdBuf->Begin();
    cmdBuf->End();

    SubmitInfo submit{};
    submit.commandBuffers.push_back(cmdBuf);
    submit.fence = fence.Get();
    EXPECT_EQ(queue->TrySubmit(submit).status, QueueSubmitStatus::ACCEPTED);

    // Query() is a non-blocking poll; it may be PENDING or SIGNALED but must not block or fail.
    const auto polled = fence->Query();
    EXPECT_NE(polled.status, FenceStatus::FAILED);

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, BinarySemaphoreChainBetweenSubmits)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(queue, nullptr);

    auto sema = MakeBinarySema(device);
    ASSERT_NE(sema.Get(), nullptr);
    EXPECT_EQ(sema->GetType(), SemaphoreType::BINARY);

    auto fence = MakeFence(device);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd1 = pool->Allocate();
    cmd1->Begin();
    cmd1->End();
    auto *cmd2 = pool->Allocate();
    cmd2->Begin();
    cmd2->End();

    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd1);
        SemaphoreSubmitInfo sig{};
        sig.semaphore = sema.Get();
        sig.stageMask = PipelineStageBit::BOTTOM;
        s.signalSemaphores.push_back(sig);
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }

    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd2);
        SemaphoreSubmitInfo wait{};
        wait.semaphore = sema.Get();
        wait.stageMask = PipelineStageBit::TOP;
        s.waitSemaphores.push_back(wait);
        s.fence = fence.Get();
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, TimelineSemaphoreCrossSubmit)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue = device->GetQueue(QueueType::GRAPHICS);
    auto timeline = MakeTimelineSema(device, 0);
    ASSERT_NE(timeline.Get(), nullptr);
    EXPECT_EQ(timeline->GetType(), SemaphoreType::TIMELINE);

    auto fence = MakeFence(device);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd1 = pool->Allocate();
    cmd1->Begin(); cmd1->End();
    auto *cmd2 = pool->Allocate();
    cmd2->Begin(); cmd2->End();

    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd1);
        SemaphoreSubmitInfo sig{};
        sig.semaphore = timeline.Get();
        sig.value     = 7;
        sig.stageMask = PipelineStageBit::BOTTOM;
        s.signalSemaphores.push_back(sig);
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }

    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd2);
        SemaphoreSubmitInfo wait{};
        wait.semaphore = timeline.Get();
        wait.value     = 7;
        wait.stageMask = PipelineStageBit::TOP;
        s.waitSemaphores.push_back(wait);
        s.fence = fence.Get();
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, TimelineHostSignalUnblocksQueueWait)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue    = device->GetQueue(QueueType::GRAPHICS);
    auto  timeline = MakeTimelineSema(device, 0);
    auto  fence    = MakeFence(device, false);
    ASSERT_NE(timeline.Get(), nullptr);
    ASSERT_NE(fence.Get(), nullptr);

    auto  pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd  = pool->Allocate();
    cmd->Begin();
    cmd->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmd);
    SemaphoreSubmitInfo wait{};
    wait.semaphore = timeline.Get();
    wait.value     = 10;
    wait.stageMask = PipelineStageBit::TOP;
    s.waitSemaphores.push_back(wait);
    s.fence = fence.Get();
    ASSERT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);

    timeline->Signal(10);
    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, MultiThreadRecordSingleSubmit)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    auto *queue = device->GetQueue(QueueType::GRAPHICS);
    auto fence = MakeFence(device);

    constexpr uint32_t NUM_THREADS = 4;
    std::vector<std::unique_ptr<CommandPool>> pools(NUM_THREADS);
    std::vector<CommandBuffer*>          cmdBufs(NUM_THREADS);

    std::vector<std::thread> workers;
    for (uint32_t i = 0; i < NUM_THREADS; ++i) {
        workers.emplace_back([&, i]() {
            pools[i]   = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
            cmdBufs[i] = pools[i]->Allocate();
            cmdBufs[i]->Begin();
            cmdBufs[i]->End();
        });
    }
    for (auto &t : workers) { t.join(); }

    SubmitInfo s{};
    for (auto *cb : cmdBufs) { s.commandBuffers.push_back(cb); }
    s.fence = fence.Get();
    EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestVulkan, QueueWaitIdle)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto *queue = device->GetQueue(QueueType::GRAPHICS);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd = pool->Allocate();
    cmd->Begin();
    cmd->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmd);
    EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);

    queue->WaitIdle();
    SUCCEED();
}

// ---------------------------------------------------------------------------
// Metal
// ---------------------------------------------------------------------------
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
using SubmitTestMetal = AuroraMetalTest;

TEST_F(SubmitTestMetal, GetGraphicsQueue)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    auto *q = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(q, nullptr);
    EXPECT_EQ(q->GetType(), QueueType::GRAPHICS);
    EXPECT_EQ(device->GetQueue(QueueType::GRAPHICS), q);
}

TEST_F(SubmitTestMetal, SubmitEmptyCmdBufWithFence)
{
    auto *device = GetDevice();
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);
    ASSERT_NE(queue, nullptr);

    auto fence = MakeFence(device, false);
    ASSERT_NE(fence.Get(), nullptr);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd = pool->Allocate();
    cmd->Begin();
    cmd->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmd);
    s.fence = fence.Get();
    EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestMetal, RejectsBinarySemaphoreSubmit)
{
    auto *device = GetDevice();
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);
    auto  sema   = MakeBinarySema(device);
    ASSERT_NE(sema.Get(), nullptr);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd = pool->Allocate();
    cmd->Begin();
    cmd->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmd);
    SemaphoreSubmitInfo sig{};
    sig.semaphore = sema.Get();
    s.signalSemaphores.push_back(sig);
    EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::REJECTED);
}

TEST_F(SubmitTestMetal, TimelineSemaphoreCrossSubmit)
{
    auto *device   = GetDevice();
    auto *queue    = device->GetQueue(QueueType::GRAPHICS);
    auto  timeline = MakeTimelineSema(device, 0);
    auto  fence    = MakeFence(device);
    ASSERT_NE(timeline.Get(), nullptr);
    EXPECT_EQ(timeline->GetType(), SemaphoreType::TIMELINE);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd1 = pool->Allocate(); cmd1->Begin(); cmd1->End();
    auto *cmd2 = pool->Allocate(); cmd2->Begin(); cmd2->End();

    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd1);
        SemaphoreSubmitInfo sig{}; sig.semaphore = timeline.Get(); sig.value = 7;
        s.signalSemaphores.push_back(sig);
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }
    {
        SubmitInfo s{};
        s.commandBuffers.push_back(cmd2);
        SemaphoreSubmitInfo wait{}; wait.semaphore = timeline.Get(); wait.value = 7;
        s.waitSemaphores.push_back(wait);
        s.fence = fence.Get();
        EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);
    }

    fence->Wait();
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
}

TEST_F(SubmitTestMetal, QueueWaitIdle)
{
    auto *device = GetDevice();
    auto *queue  = device->GetQueue(QueueType::GRAPHICS);

    auto pool = std::unique_ptr<CommandPool>(device->CreateCommandPool(QueueType::GRAPHICS));
    auto *cmd = pool->Allocate();
    cmd->Begin(); cmd->End();

    SubmitInfo s{};
    s.commandBuffers.push_back(cmd);
    EXPECT_EQ(queue->TrySubmit(s).status, QueueSubmitStatus::ACCEPTED);

    queue->WaitIdle();
    SUCCEED();
}
#endif
