//
// Created on 2026/04/01.
//

#include "AuroraTestHelper.h"

#include <chrono>
#include <thread>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::test;

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
using SyncTestMetal = AuroraMetalTest;
#endif
#if defined(SKY_PLATFORM_WINDOWS)
using SyncTestD3D12 = AuroraD3D12Test;
#endif

// ---------------------------------------------------------------------------
// Vulkan
// ---------------------------------------------------------------------------
using SyncTestVulkan = AuroraVulkanTest;

TEST_F(SyncTestVulkan, CreateFenceSignaled)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Fence::Descriptor desc = {};
    desc.createSignaled    = true;

    auto *fence = device->CreateFence(desc);
    ASSERT_NE(fence, nullptr);
    CounterPtr<Fence> guard(fence);

    // signaled fence should return immediately
    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
    fence->Wait();
    EXPECT_TRUE(fence->TryReset().Succeeded());
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
}

TEST_F(SyncTestVulkan, CreateFenceUnsignaled)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Fence::Descriptor desc = {};
    desc.createSignaled    = false;

    auto *fence = device->CreateFence(desc);
    ASSERT_NE(fence, nullptr);
    CounterPtr<Fence> guard(fence);
}

TEST_F(SyncTestVulkan, CreateSemaphore)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    aurora::Semaphore::Descriptor desc = {};
    desc.initialValue                  = 0;

    auto *sema = device->CreateSema(desc);
    ASSERT_NE(sema, nullptr);
    CounterPtr<aurora::Semaphore> guard(sema);
}

// ---------------------------------------------------------------------------
// D3D12
// ---------------------------------------------------------------------------
#if defined(SKY_PLATFORM_WINDOWS)
TEST_F(SyncTestD3D12, CreateFenceSignaled)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Fence::Descriptor desc = {};
    desc.createSignaled    = true;

    auto *fence = device->CreateFence(desc);
    ASSERT_NE(fence, nullptr);
    CounterPtr<Fence> guard(fence);

    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
    fence->Wait();
    EXPECT_TRUE(fence->TryReset().Succeeded());
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
}

TEST_F(SyncTestD3D12, CreateSemaphore)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    aurora::Semaphore::Descriptor desc = {};
    desc.type                          = SemaphoreType::TIMELINE;
    desc.initialValue                  = 0;

    auto *sema = device->CreateSema(desc);
    ASSERT_NE(sema, nullptr);
    CounterPtr<aurora::Semaphore> guard(sema);
    EXPECT_EQ(sema->GetType(), SemaphoreType::TIMELINE);

    aurora::Semaphore::Descriptor binaryDesc = {};
    binaryDesc.type                          = SemaphoreType::BINARY;
    EXPECT_EQ(device->CreateSema(binaryDesc), nullptr);
}
#endif

#if defined(SKY_PLATFORM_MACOS) || defined(SKY_PLATFORM_IOS)
TEST_F(SyncTestMetal, CreateFenceSignaled)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Fence::Descriptor desc = {};
    desc.createSignaled    = true;

    auto *fence = device->CreateFence(desc);
    ASSERT_NE(fence, nullptr);
    CounterPtr<Fence> guard(fence);

    EXPECT_EQ(fence->Query().status, FenceStatus::SIGNALED);
    fence->Wait();
    EXPECT_TRUE(fence->TryReset().Succeeded());
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
}

TEST_F(SyncTestMetal, CreateFenceUnsignaled)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    Fence::Descriptor desc = {};
    desc.createSignaled    = false;

    auto *fence = device->CreateFence(desc);
    ASSERT_NE(fence, nullptr);
    CounterPtr<Fence> guard(fence);
    EXPECT_EQ(fence->Query().status, FenceStatus::PENDING);
}

TEST_F(SyncTestMetal, CreateSemaphore)
{
    auto *device = GetDevice();
    ASSERT_NE(device, nullptr);

    aurora::Semaphore::Descriptor desc = {};
    desc.type                          = SemaphoreType::TIMELINE;
    desc.initialValue                  = 2;

    auto *sema = device->CreateSema(desc);
    ASSERT_NE(sema, nullptr);
    CounterPtr<aurora::Semaphore> guard(sema);
    EXPECT_EQ(sema->GetType(), SemaphoreType::TIMELINE);
    sema->Signal(3);
}
#endif
