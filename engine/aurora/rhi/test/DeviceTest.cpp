//
// Created by Zach Lee on 2026/3/30.
//

#include "AuroraTestHelper.h"
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/DirectFrameContext.h>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

using DeviceTestVulkan = AuroraVulkanTest;
#if defined(SKY_PLATFORM_WINDOWS)
using DeviceTestD3D12 = AuroraD3D12Test;
#endif
#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
using DeviceTestMetal = AuroraMetalTest;
#endif

TEST_F(DeviceTestVulkan, InstanceInitialized)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
}

TEST_F(DeviceTestVulkan, DeviceInfo)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    const auto &info = device->GetDeviceInfo();
    EXPECT_FALSE(info.empty());
}

TEST_F(DeviceTestVulkan, CreateRenderBackend)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    RenderBackendInit init{};
    init.inflightFrames = 3;
    auto created        = device->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(created));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(created));
    ASSERT_NE(backend, nullptr);
    EXPECT_GT(backend->GetDeviceEpoch(), 0u);
}

#if defined(SKY_PLATFORM_WINDOWS)
TEST_F(DeviceTestD3D12, InstanceInitialized)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
}

TEST_F(DeviceTestD3D12, DeviceInfo)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    const auto &info = device->GetDeviceInfo();
    EXPECT_FALSE(info.empty());
}

TEST_F(DeviceTestD3D12, CreateDirectFrameContext)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    DirectFrameContextInitInfo info{};
    info.inflightNum        = 3;
    DirectFrameContext *ctx = device->CreateDirectFrameContext(info);
    ASSERT_NE(ctx, nullptr);

    // Direct frame rotation requires a matching queue submission for each reset fence.
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->TryBeginFrame()));
        SubmitInfo submit;
        submit.fence = ctx->GetFrameFence();
        ASSERT_EQ(device->GetQueue(QueueType::GRAPHICS)->TrySubmit(submit).status, QueueSubmitStatus::ACCEPTED);
        ASSERT_TRUE(submit.fence->WaitFor(5'000'000'000ULL));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->EndFrame()));
    }

    delete ctx;
}
#endif

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
TEST_F(DeviceTestMetal, InstanceInitialized)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
}

TEST_F(DeviceTestMetal, DeviceInfo)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    const auto &info = device->GetDeviceInfo();
    EXPECT_FALSE(info.empty());
}

TEST_F(DeviceTestMetal, CreateRenderBackend)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    RenderBackendInit init{};
    init.inflightFrames = 3;
    auto created        = device->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(created));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(created));
    ASSERT_NE(backend, nullptr);
    EXPECT_GT(backend->GetDeviceEpoch(), 0u);
}
#endif
