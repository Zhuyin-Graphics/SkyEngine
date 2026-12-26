//
// Created by Zach Lee on 2026/3/30.
//

#include "AuroraTestHelper.h"

#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>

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
    EXPECT_EQ(backend->GetAPI(), API::VULKAN);
    EXPECT_NE(backend->GetUploadTimelineId(), INVALID_TIMELINE_ID);

    FrameContextInit ctxInit{};
    ctxInit.inflightFrames = 3;
    auto ctxCreated        = backend->CreateFrameContext(ctxInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxCreated));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxCreated));
    ASSERT_NE(ctx, nullptr);
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(std::get<BackendFrameSlot>(slotRes))));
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

TEST_F(DeviceTestD3D12, CreateRenderBackend)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);
    RenderBackendInit init{};
    init.inflightFrames = 3;
    auto created        = device->CreateRenderBackend(init);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IRenderBackend>>(created));
    auto backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(created));
    ASSERT_NE(backend, nullptr);
    EXPECT_EQ(backend->GetAPI(), API::DX12);
    EXPECT_NE(backend->GetUploadTimelineId(), INVALID_TIMELINE_ID);

    FrameContextInit ctxInit{};
    ctxInit.inflightFrames = 3;
    auto ctxCreated        = backend->CreateFrameContext(ctxInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxCreated));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxCreated));
    ASSERT_NE(ctx, nullptr);
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(std::get<BackendFrameSlot>(slotRes))));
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
    EXPECT_EQ(backend->GetAPI(), API::METAL);
    EXPECT_NE(backend->GetUploadTimelineId(), INVALID_TIMELINE_ID);

    FrameContextInit ctxInit{};
    ctxInit.inflightFrames = 3;
    auto ctxCreated        = backend->CreateFrameContext(ctxInit);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<IFrameContext>>(ctxCreated));
    auto ctx = std::move(std::get<std::unique_ptr<IFrameContext>>(ctxCreated));
    ASSERT_NE(ctx, nullptr);
    const auto slotRes = ctx->BeginSlot();
    ASSERT_TRUE(std::holds_alternative<BackendFrameSlot>(slotRes));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(ctx->Discard(std::get<BackendFrameSlot>(slotRes))));
}
#endif
