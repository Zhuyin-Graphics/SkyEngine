#include <aurora/backend/BackendTypes.h>
#include <aurora/backend/BindlessTypes.h>
#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/MockRenderBackend.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

using namespace sky::aurora;

TEST(DeviceConcurrencyBlindTest, MultiThreadConcurrentCreateQueryDestroyAndBindlessStress)
{
    MockRenderBackend backend;

    constexpr uint32_t    kThreads = 8u;
    constexpr uint32_t    kIters   = 200u;
    std::atomic<bool>     go{false};
    std::atomic<bool>     reclaimStop{false};
    std::atomic<uint32_t> failures{0u};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (uint32_t t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (uint32_t i = 0; i < kIters; ++i) {
                const uint64_t    bufSize = 256u + ((t * 31u + i) % 16u) * 64u;
                BackendBufferDesc bDesc{};
                bDesc.size      = bufSize;
                bDesc.usage     = BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::TRANSFER_DST;
                bDesc.memory    = MemoryType::CPU_TO_GPU;
                const auto bRes = backend.CreateBuffer(bDesc);
                if (!std::holds_alternative<BufferHandle>(bRes)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                    continue;
                }
                const auto bh = std::get<BufferHandle>(bRes);
                if (!bh.IsValid()) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
                const auto queriedB = backend.GetBufferDesc(bh);
                if (!queriedB.has_value() || queriedB->size != bufSize) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
                const std::array<std::byte, 16> payload{};
                if (!std::holds_alternative<FrameOperationComplete>(backend.WriteHostBuffer(bh, 0u, payload))) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }

                const auto blBufRes = backend.RegisterBindlessBuffer(bh, BindlessResourceKind::STORAGE_BUFFER);
                if (!std::holds_alternative<BindlessHandle>(blBufRes)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    const auto blh = std::get<BindlessHandle>(blBufRes);
                    if (!blh.IsValid() || !std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(blh))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    // Double unregister must fail closed.
                    if (!std::holds_alternative<FrameError>(backend.UnregisterBindless(blh))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                BackendImageDesc iDesc{};
                iDesc.imageType = ImageType::IMAGE_2D;
                iDesc.format    = PixelFormat::RGBA8_UNORM;
                iDesc.extent    = Extent3D{8u + (i & 7u), 8u, 1u};
                iDesc.usage     = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::STORAGE;
                const auto iRes = backend.CreateImage(iDesc);
                if (!std::holds_alternative<ImageHandle>(iRes)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    const auto ih       = std::get<ImageHandle>(iRes);
                    const auto queriedI = backend.GetImageDesc(ih);
                    if (!queriedI.has_value() || queriedI->extent.width != iDesc.extent.width) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    const auto blImgRes = backend.RegisterBindlessImage(ih, BindlessResourceKind::SAMPLED_IMAGE);
                    if (std::holds_alternative<BindlessHandle>(blImgRes)) {
                        (void)backend.UnregisterBindless(std::get<BindlessHandle>(blImgRes));
                    } else {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (!std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(ih))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (backend.GetImageDesc(ih).has_value()) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                BackendSamplerDesc sDesc{};
                sDesc.minLod    = static_cast<float>(i % 4u);
                sDesc.maxLod    = 8.f;
                const auto sRes = backend.CreateSampler(sDesc);
                if (!std::holds_alternative<SamplerHandle>(sRes)) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    const auto sh       = std::get<SamplerHandle>(sRes);
                    const auto queriedS = backend.GetSamplerDesc(sh);
                    if (!queriedS.has_value() || queriedS->minLod != sDesc.minLod) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    const auto blSmpRes = backend.RegisterBindlessSampler(sh);
                    if (std::holds_alternative<BindlessHandle>(blSmpRes)) {
                        (void)backend.UnregisterBindless(std::get<BindlessHandle>(blSmpRes));
                    } else {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (!std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(sh))) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                    if (backend.GetSamplerDesc(sh).has_value()) {
                        failures.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                if (!std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(bh))) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
                if (backend.GetBufferDesc(bh).has_value()) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    std::thread reclaimThread([&]() {
        while (!reclaimStop.load(std::memory_order_acquire)) {
            (void)backend.CaptureRetireSet();
            (void)backend.ReclaimRetired();
            std::this_thread::yield();
        }
    });

    go.store(true, std::memory_order_release);
    for (auto &w : workers) {
        w.join();
    }
    reclaimStop.store(true, std::memory_order_release);
    reclaimThread.join();

    EXPECT_EQ(failures.load(), 0u);
    backend.WaitIdle();
    while (backend.ReclaimRetired() > 0u) {
    }
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.samplers, 0u);
    EXPECT_EQ(counts.bindless, 0u);
}

TEST(DeviceConcurrencyBlindTest, HandleGenerationAndStaleDestructionChecks)
{
    MockRenderBackend backend;

    BackendBufferDesc bDesc{};
    bDesc.size    = 256u;
    bDesc.usage   = BufferUsageFlagBit::STORAGE;
    const auto h1 = std::get<BufferHandle>(backend.CreateBuffer(bDesc));
    ASSERT_TRUE(h1.IsValid());

    // Destroy + recreate bumps generation; stale h1 must fail closed without destroying live h2.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(h1)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(h1)));
    EXPECT_FALSE(backend.GetBufferDesc(h1).has_value());
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(h1, BindlessResourceKind::STORAGE_BUFFER)));

    const auto h2 = std::get<BufferHandle>(backend.CreateBuffer(bDesc));
    ASSERT_TRUE(h2.IsValid());
    EXPECT_NE(h1, h2);
    if (h1.index == h2.index) {
        EXPECT_GT(h2.generation, h1.generation);
    }
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(h1)));
    EXPECT_TRUE(backend.GetBufferDesc(h2).has_value());

    // Wrong generation on live index fails query, bindless registration, and destroy.
    BufferHandle staleGen = h2;
    staleGen.generation += 5u;
    EXPECT_FALSE(backend.GetBufferDesc(staleGen).has_value());
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyBuffer(staleGen)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(staleGen, BindlessResourceKind::STORAGE_BUFFER)));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyBuffer(h2)));

    // Same generational guarantee for images and samplers.
    BackendImageDesc iDesc{};
    iDesc.format    = PixelFormat::RGBA8_UNORM;
    iDesc.extent    = Extent3D{8u, 8u, 1u};
    iDesc.usage     = ImageUsageFlagBit::SAMPLED;
    const auto img1 = std::get<ImageHandle>(backend.CreateImage(iDesc));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img1)));
    const auto img2 = std::get<ImageHandle>(backend.CreateImage(iDesc));
    EXPECT_NE(img1, img2);
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroyImage(img1)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroyImage(img2)));

    const auto smp1 = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp1)));
    const auto smp2 = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));
    EXPECT_NE(smp1, smp2);
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.DestroySampler(smp1)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.DestroySampler(smp2)));

    backend.WaitIdle();
    while (backend.ReclaimRetired() > 0u) {
    }
    const auto counts = backend.GetLiveResourceCounts();
    EXPECT_EQ(counts.buffers, 0u);
    EXPECT_EQ(counts.images, 0u);
    EXPECT_EQ(counts.samplers, 0u);
}

TEST(DeviceConcurrencyBlindTest, BindlessRegistrationNegativeValidationAndDoubleUnregister)
{
    EXPECT_TRUE(IsValidBindlessCapability(BindlessCapability::NONE));
    EXPECT_TRUE(IsValidBindlessCapability(BindlessCapability::INDEX_HEAP));
    EXPECT_TRUE(IsValidBindlessCapability(BindlessCapability::DESCRIPTOR_INDEXING));
    EXPECT_TRUE(IsValidBindlessCapability(BindlessCapability::HANDLE_TABLE));
    EXPECT_FALSE(IsValidBindlessCapability(BindlessCapability::END));
    EXPECT_FALSE(IsValidBindlessCapability(static_cast<BindlessCapability>(99u)));

    EXPECT_TRUE(IsValidBindlessResourceKind(BindlessResourceKind::SAMPLED_IMAGE));
    EXPECT_TRUE(IsValidBindlessResourceKind(BindlessResourceKind::STORAGE_IMAGE));
    EXPECT_TRUE(IsValidBindlessResourceKind(BindlessResourceKind::STORAGE_BUFFER));
    EXPECT_TRUE(IsValidBindlessResourceKind(BindlessResourceKind::UNIFORM_BUFFER));
    EXPECT_TRUE(IsValidBindlessResourceKind(BindlessResourceKind::SAMPLER));
    EXPECT_FALSE(IsValidBindlessResourceKind(BindlessResourceKind::END));
    EXPECT_FALSE(IsValidBindlessResourceKind(static_cast<BindlessResourceKind>(99u)));

    MockRenderBackend backend;

    BackendBufferDesc storageOnlyDesc{};
    storageOnlyDesc.size  = 512u;
    storageOnlyDesc.usage = BufferUsageFlagBit::STORAGE;
    const auto storageBuf = std::get<BufferHandle>(backend.CreateBuffer(storageOnlyDesc));

    BackendImageDesc sampledOnlyDesc{};
    sampledOnlyDesc.format = PixelFormat::RGBA8_UNORM;
    sampledOnlyDesc.extent = Extent3D{8u, 8u, 1u};
    sampledOnlyDesc.usage  = ImageUsageFlagBit::SAMPLED;
    const auto sampledImg  = std::get<ImageHandle>(backend.CreateImage(sampledOnlyDesc));

    const auto sampler = std::get<SamplerHandle>(backend.CreateSampler(BackendSamplerDesc{}));

    // Usage mismatches and kind mismatches must fail closed.
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::UNIFORM_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::SAMPLED_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::END)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 512u, 64u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(storageBuf, BindlessResourceKind::STORAGE_BUFFER, 256u, 512u)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::STORAGE_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::STORAGE_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(sampledImg, BindlessResourceKind::END)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessBuffer(BufferHandle{}, BindlessResourceKind::STORAGE_BUFFER)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessImage(ImageHandle{}, BindlessResourceKind::SAMPLED_IMAGE)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.RegisterBindlessSampler(SamplerHandle{})));

    // Valid registration, wrong-kind unregister rejected, valid unregister succeeds, double unregister rejected.
    const auto blRes = backend.RegisterBindlessSampler(sampler);
    ASSERT_TRUE(std::holds_alternative<BindlessHandle>(blRes));
    const auto bl = std::get<BindlessHandle>(blRes);

    BindlessHandle wrongKind = bl;
    wrongKind.kind           = BindlessResourceKind::SAMPLED_IMAGE;
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(wrongKind)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(BindlessHandle{})));

    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(backend.UnregisterBindless(bl)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(backend.UnregisterBindless(bl)));

    (void)backend.DestroyBuffer(storageBuf);
    (void)backend.DestroyImage(sampledImg);
    (void)backend.DestroySampler(sampler);
}
