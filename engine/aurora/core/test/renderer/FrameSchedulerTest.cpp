//
// Created on 2026/10/17.
//

#include "GpuTestSupport.h"
#include "graph/FrameGraphBuilder.h"

#include <D3D12Device.h>
#include <VulkanInstance.h>
#include <algorithm>
#include <aurora/rhi/SwapChain.h>
#include <d3d12sdklayers.h>
#include <map>
#include <windows.h>

namespace {
    struct VulkanSurfaceProbe {
        explicit VulkanSurfaceProbe(VulkanDevice &device)
            : functions(const_cast<VulkanInstanceFunctions &>(device.GetVulkanInstance().GetInstanceFn()))
            , saved(functions)
            , deviceFunctions(const_cast<VulkanDeviceFunctions &>(device.GetDeviceFn()))
            , savedDevice(deviceFunctions)
        {
            active                                              = this;
            functions.vkGetPhysicalDeviceSurfaceCapabilitiesKHR = [](VkPhysicalDevice gpu, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *caps) {
                ++active->capsQueries;
                if (active->capsResult != VK_SUCCESS)
                    return active->capsResult;
                const auto result = active->saved.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, caps);
                if (result == VK_SUCCESS && active->changeCaps)
                    active->changeCaps(*caps);
                return result;
            };
            functions.vkGetPhysicalDeviceSurfaceFormatsKHR = [](VkPhysicalDevice gpu, VkSurfaceKHR surface, uint32_t *count,
                                                                VkSurfaceFormatKHR *formats) {
                ++active->formatQueries;
                if (active->formatResult != VK_SUCCESS)
                    return active->formatResult;
                const auto result = active->saved.vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, count, formats);
                if (result == VK_SUCCESS && formats && active->formatIncomplete)
                    return VK_INCOMPLETE;
                if (result == VK_SUCCESS && formats && active->reverseFormats)
                    std::reverse(formats, formats + *count);
                if (result == VK_SUCCESS && formats && active->changeFormats)
                    active->changeFormats(*count, formats);
                return result;
            };
            functions.vkGetPhysicalDeviceSurfacePresentModesKHR = [](VkPhysicalDevice gpu, VkSurfaceKHR surface, uint32_t *count,
                                                                     VkPresentModeKHR *modes) {
                ++active->modeQueries;
                if (active->modeResult != VK_SUCCESS)
                    return active->modeResult;
                const auto result = active->saved.vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, count, modes);
                if (result == VK_SUCCESS && modes && active->modeIncomplete)
                    return VK_INCOMPLETE;
                if (result == VK_SUCCESS && modes && active->changeModes)
                    active->changeModes(*count, modes);
                return result;
            };
            deviceFunctions.vkAcquireNextImageKHR = [](VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore,
                                                       VkFence fence, uint32_t *index) {
                if (active->acquireOutOfDate)
                    return VK_ERROR_OUT_OF_DATE_KHR;
                const auto result = active->savedDevice.vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index);
                return result == VK_SUCCESS && active->acquireSuboptimal ? VK_SUBOPTIMAL_KHR : result;
            };
            deviceFunctions.vkQueuePresentKHR = [](VkQueue queue, const VkPresentInfoKHR *info) {
                if (info->swapchainCount == 1 && info->waitSemaphoreCount == 1)
                    active->presented.push_back({info->pSwapchains[0], info->pImageIndices[0], info->pWaitSemaphores[0]});
                if (info->pNext)
                    ++active->presentExtensions;
                const auto result = active->savedDevice.vkQueuePresentKHR(queue, info);
                return result == VK_SUCCESS && active->presentSuboptimal ? VK_SUBOPTIMAL_KHR : result;
            };
            deviceFunctions.vkCreateSwapchainKHR = [](VkDevice device, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *allocator,
                                                      VkSwapchainKHR *swapchain) {
                const auto result = active->savedDevice.vkCreateSwapchainKHR(device, info, allocator, swapchain);
                if (result == VK_SUCCESS) {
                    active->createdPresentMode = info->presentMode;
                    ++active->createdSwapchains;
                }
                return result;
            };
            deviceFunctions.vkDestroySwapchainKHR = [](VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator) {
                ++active->destroyedSwapchains;
                active->savedDevice.vkDestroySwapchainKHR(device, swapchain, allocator);
            };
            deviceFunctions.vkQueueWaitIdle = [](VkQueue queue) {
                ++active->queueDrains;
                return active->savedDevice.vkQueueWaitIdle(queue);
            };
        }
        ~VulkanSurfaceProbe()
        {
            functions       = saved;
            deviceFunctions = savedDevice;
            active          = nullptr;
        }
        VulkanInstanceFunctions                              &functions;
        const VulkanInstanceFunctions                         saved;
        VulkanDeviceFunctions                                &deviceFunctions;
        const VulkanDeviceFunctions                           savedDevice;
        VkResult                                              capsResult   = VK_SUCCESS;
        VkResult                                              formatResult = VK_SUCCESS, modeResult = VK_SUCCESS;
        std::function<void(VkSurfaceCapabilitiesKHR &)>       changeCaps;
        std::function<void(uint32_t &, VkSurfaceFormatKHR *)> changeFormats;
        std::function<void(uint32_t &, VkPresentModeKHR *)>   changeModes;
        bool                                                  reverseFormats    = false;
        bool                                                  acquireSuboptimal = false, presentSuboptimal = false, acquireOutOfDate = false;
        bool                                                  formatIncomplete = false, modeIncomplete = false;
        uint32_t                                              capsQueries   = 0;
        uint32_t                                              formatQueries = 0, modeQueries = 0;
        VkPresentModeKHR                                      createdPresentMode = VK_PRESENT_MODE_MAX_ENUM_KHR;
        struct PresentRecord {
            VkSwapchainKHR swapchain;
            uint32_t       image;
            VkSemaphore    semaphore;
        };
        std::vector<PresentRecord>        presented;
        uint32_t                          presentExtensions = 0, createdSwapchains = 0, destroyedSwapchains = 0, queueDrains = 0;
        static inline VulkanSurfaceProbe *active = nullptr;
    };

    void PumpWindows()
    {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    struct OutputWindow {
        OutputWindow()
        {
            WNDCLASSW cls{};
            cls.lpfnWndProc   = DefWindowProcW;
            cls.hInstance     = GetModuleHandleW(nullptr);
            cls.lpszClassName = L"AuroraB11Output";
            RegisterClassW(&cls);
            handle = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName, L"Aurora output test", WS_POPUP, 0, 0, 96, 64, nullptr,
                                     nullptr, cls.hInstance, nullptr);
            ShowWindow(handle, SW_SHOWNOACTIVATE);
            PumpWindows();
        }
        ~OutputWindow()
        {
            if (handle)
                DestroyWindow(handle);
        }
        void Resize(uint32_t width, uint32_t height)
        {
            SetWindowPos(handle, nullptr, 0, 0, width, height, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOZORDER);
            PumpWindows();
        }
        HWND handle = nullptr;
    };

    struct AcquiredSurfaceItem {
        SurfaceHandle        surface;
        AcquiredSurfaceImage acquired;
    };

    FrameGraphImage MakeSurfaceGraphImage(SurfaceHandle surface, const AcquiredSurfaceImage &acquired)
    {
        FrameGraphImage image{};
        image.image                = acquired.image;
        image.surface              = surface;
        image.surfaceAcquireSerial = acquired.acquireSerial;
        image.descriptor.imageType = ImageType::IMAGE_2D;
        image.descriptor.format    = acquired.format;
        image.descriptor.extent    = {acquired.extent.width, acquired.extent.height, 1};
        image.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
        image.initial              = ImageLayout::UNDEFINED;
        image.final                = ImageLayout::PRESENT;
        image.initialized          = false;
        return image;
    }

    class FrameOutputs : public testing::TestWithParam<uint32_t> {
    protected:
        void SetUp() override
        {
            device = gputest::AcquireSharedDevice(GetParam() == 2 ? API::DX12 : API::VULKAN, GetParam() != 1);
            ASSERT_TRUE(device);
            if (GetParam() == 2) {
                ASSERT_TRUE(SUCCEEDED(static_cast<D3D12Device *>(device)->GetNativeHandle()->QueryInterface(IID_PPV_ARGS(&debug))));
                debug->ClearStoredMessages();
            }
            pool    = CreateTestWorkerPool(3);
            ASSERT_TRUE(pool);
            context = CreateTestBackend(*device, RenderBackendInit{});
            ASSERT_TRUE(context);
            frameContext = CreateTestFrameContext(*context, FrameContextInit{});
            ASSERT_TRUE(frameContext);
        }
        void TearDown() override
        {
            ResetTestFrameContext(frameContext);
            context.reset();
            pool.reset();
            windows.clear();
            debug.Reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        SurfaceHandle AddSurface(uint32_t width = 96, uint32_t height = 64)
        {
            windows.push_back(std::make_unique<OutputWindow>());
            BackendSurfaceDesc desc{};
            desc.windowHandle    = windows.back()->handle;
            desc.width           = width;
            desc.height          = height;
            desc.preferredFormat = PixelFormat::BGRA8_UNORM;
            auto created         = context->CreateSurface(desc);
            EXPECT_TRUE(std::holds_alternative<SurfaceHandle>(created));
            auto *handle = std::get_if<SurfaceHandle>(&created);
            return handle ? *handle : SurfaceHandle{};
        }
        SwapChainPtr CreateRawSwapChain(uint32_t width = 96, uint32_t height = 64)
        {
            windows.push_back(std::make_unique<OutputWindow>());
            SwapChain::Descriptor desc{};
            desc.window          = windows.back()->handle;
            desc.width           = width;
            desc.height          = height;
            desc.preferredFormat = PixelFormat::BGRA8_UNORM;
            return SwapChainPtr(device->CreateSwapChain(desc));
        }
        void Pump()
        {
            PumpWindows();
            std::array<FrameCompletion, 4> completed{};
            const auto                     count = frameContext->PollCompleted(completed);
            for (size_t i = 0; i < count; ++i)
                EXPECT_EQ(completed[i].status, FrameCompletionStatus::COMPLETE);
            completedCount += static_cast<uint32_t>(count);
        }
        bool Until(const std::function<bool()> &predicate)
        {
            const auto start    = std::chrono::steady_clock::now();
            const auto deadline = start + 8s;
            do {
                Pump();
                if (predicate())
                    return true;
                gputest::PollWait(start);
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        }
        BackendFrameSlot Begin()
        {
            BeginBackendSlotResult result;
            EXPECT_TRUE(Until([&] {
                result = frameContext->BeginSlot();
                return !std::holds_alternative<FrameBusy>(result);
            }));
            EXPECT_TRUE(std::holds_alternative<BackendFrameSlot>(result));
            return std::holds_alternative<BackendFrameSlot>(result) ? std::get<BackendFrameSlot>(result) : BackendFrameSlot{};
        }
        std::unique_ptr<RecordedFrame> Record(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph)
        {
            auto compiled = frameContext->Compile(slot, std::move(graph));
            if (const auto *error = std::get_if<FrameError>(&compiled)) {
                ADD_FAILURE() << error->message << " native=" << error->cause.nativeCode;
                return {};
            }
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                return {};
            auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            auto dispatched = frameContext->Dispatch(plan, WorkerPoolView(pool));
            if (!std::holds_alternative<EncodingTicket>(dispatched)) {
                ADD_FAILURE();
                return {};
            }
            const auto         ticket = std::get<EncodingTicket>(dispatched);
            FrameCollectResult result;
            EXPECT_TRUE(Until([&] {
                result = frameContext->TryCollect(ticket);
                return !std::holds_alternative<FramePending>(result);
            }));
            if (const auto *error = std::get_if<EncodingFailed>(&result))
                ADD_FAILURE() << error->error.message;
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(result))
                return {};
            return std::move(std::get<std::unique_ptr<RecordedFrame>>(result));
        }
        std::shared_ptr<const FrozenFrameGraph> GraphForSurfaces(std::span<const AcquiredSurfaceItem> items)
        {
            FrameGraphBuilder builder;
            for (const auto &item : items) {
                const auto imported = builder.Import(MakeSurfaceGraphImage(item.surface, item.acquired));
                if (!std::holds_alternative<GraphImageHandle>(imported)) {
                    ADD_FAILURE();
                    return {};
                }
                const auto      image = std::get<GraphImageHandle>(imported);
                FrameRasterPass pass;
                pass.color = image;
                pass.clear = {0.25f, 0.5f, 0.75f, 1.f};
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(image)));
            }
            auto frozen = builder.Freeze();
            if (!std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen)) {
                ADD_FAILURE();
                return {};
            }
            return std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen));
        }
        SurfaceAcquireResult AcquireReady(SurfaceHandle surface)
        {
            SurfaceAcquireResult result;
            EXPECT_TRUE(Until([&] {
                result = context->AcquireSurface(surface, 1'000'000u);
                return result.status != PresentationStatus::BUSY;
            }));
            return result;
        }
        size_t RenderSurfaces(std::span<const SurfaceHandle> surfaces)
        {
            if (surfaces.empty())
                return 0;
            const auto                       slot = Begin();
            std::vector<AcquiredSurfaceItem> items;
            std::vector<SurfacePresentItem>  presents;
            for (const auto surface : surfaces) {
                const auto acq = AcquireReady(surface);
                if (acq.status != PresentationStatus::READY)
                    continue;
                items.push_back({surface, acq.acquired});
                presents.push_back({surface, acq.acquired.acquireSerial});
            }
            if (items.empty()) {
                (void)frameContext->Discard(slot);
                return 0;
            }
            auto recorded = Record(slot, GraphForSurfaces(items));
            if (!recorded) {
                for (const auto &item : items)
                    (void)context->AbandonSurface(item.surface, item.acquired.acquireSerial);
                (void)frameContext->Discard(slot);
                return 0;
            }
            const auto submitted = frameContext->Submit(recorded, presents);
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(submitted));
            if (std::holds_alternative<SubmissionRejected>(submitted)) {
                recorded.reset();
                for (const auto &item : items)
                    (void)context->AbandonSurface(item.surface, item.acquired.acquireSerial);
                (void)frameContext->Discard(slot);
                return 0;
            }
            return items.size();
        }
        void VerifySkippedOutputSubmission(bool skipAll)
        {
            const auto first  = AddSurface();
            const auto second = AddSurface();
            ASSERT_TRUE(first.IsValid() && second.IsValid());

            const auto slot = Begin();

            const auto source = CreateBackendBuffer(*context, 16, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
            const auto target = CreateBackendBuffer(*context, 272, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_TO_CPU);
            ASSERT_TRUE(source.IsValid() && target.IsValid());
            const std::array<uint32_t, 4> expected{11, 22, 33, 44};
            ASSERT_TRUE(
                std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, std::as_bytes(std::span{expected}))));

            FrameGraphBuilder builder;
            const auto        src =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, source, CopyBufferState::HOST_WRITE, CopyBufferState::COPY_SOURCE, true));
            const auto dst =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, target, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, dst, 0, 0, 16})));
            Image::Descriptor imageInfo;
            imageInfo.format     = PixelFormat::RGBA8_UNORM;
            imageInfo.extent     = {8, 8, 1};
            imageInfo.usage      = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
            const auto transient = builder.CreateTransient(imageInfo);
            ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(transient));
            FrameRasterPass offscreen;
            offscreen.color = std::get<GraphImageHandle>(transient);
            offscreen.clear = {1.f, 0.f, 0.f, 1.f};
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(offscreen)));
            BufferImageCopy region;
            region.bufferOffset = 16;
            region.imageExtent  = imageInfo.extent;
            region.subRange     = {0, 0, 1, AspectFlagBit::COLOR_BIT};
            ASSERT_TRUE(
                std::holds_alternative<FrameOperationComplete>(builder.Copy({dst, offscreen.color, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 272})));

            // Force surface acquisition skip on first (or both) surfaces while offscreen & copy work proceed.
            std::vector<SurfacePresentItem> presents;
            if (GetParam() != 2) {
                VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
                probe.acquireOutOfDate = true;
                EXPECT_EQ(context->AcquireSurface(first, 0).status, PresentationStatus::OUT_OF_DATE);
                if (skipAll)
                    EXPECT_EQ(context->AcquireSurface(second, 0).status, PresentationStatus::OUT_OF_DATE);
            } else {
                // Simulate skipping surfaces before acquisition on DX12; acquire second only when !skipAll.
                windows[0]->Resize(128, 80);
                EXPECT_EQ(context->QuerySurface(first).status, PresentationStatus::OUT_OF_DATE);
                if (skipAll) {
                    windows[1]->Resize(128, 80);
                    EXPECT_EQ(context->QuerySurface(second).status, PresentationStatus::OUT_OF_DATE);
                }
            }
            if (!skipAll) {
                const auto acq = AcquireReady(second);
                ASSERT_EQ(acq.status, PresentationStatus::READY);
                const auto imported = builder.Import(MakeSurfaceGraphImage(second, acq.acquired));
                ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(imported));
                FrameRasterPass pass;
                pass.color = std::get<GraphImageHandle>(imported);
                pass.clear = {0.f, 1.f, 0.f, 1.f};
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(pass.color)));
                presents.push_back({second, acq.acquired.acquireSerial});
            }

            auto frozen = builder.Freeze();
            ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
            auto recorded = Record(slot, std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen)));
            ASSERT_TRUE(recorded);
            ASSERT_TRUE(recorded->GetGraphReceipt());
            const std::vector<uint32_t> expectedPasses = skipAll ? std::vector<uint32_t>{0, 1, 2} : std::vector<uint32_t>{0, 1, 2, 3};
            EXPECT_EQ(recorded->GetGraphReceipt()->passes, expectedPasses);
            const std::array<ReadbackRequest, 1> readbacks{MakeBufferReadback(target, 272)};
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recorded, presents, readbacks)));
            ASSERT_TRUE(Until([&] { return completedCount == 1; }));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(first)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(second)));
            const auto readback = TakeReadbackBytes(*frameContext);
            ASSERT_EQ(readback.size(), 272u);
            EXPECT_EQ(std::memcmp(readback.data(), expected.data(), sizeof(expected)), 0);
            const std::array<uint8_t, 4> red{255, 0, 0, 255};
            for (uint32_t pixel = 0; pixel < 64; ++pixel)
                EXPECT_EQ(std::memcmp(readback.data() + 16 + pixel * 4, red.data(), red.size()), 0) << pixel;
        }
        Device                                    *device = nullptr;
        std::unique_ptr<TestRenderWorkerPool>      pool;
        std::unique_ptr<IRenderBackend>            context;
        std::unique_ptr<IFrameContext>             frameContext;
        std::vector<std::unique_ptr<OutputWindow>> windows;
        uint32_t                                   completedCount = 0;
        Microsoft::WRL::ComPtr<ID3D12InfoQueue>    debug;
    };
    class FrameOutputsRaster : public FrameOutputs {};
    class VulkanFrameOutputs : public FrameOutputs {};
} // namespace

TEST_P(FrameOutputsRaster, QuerySurfaceDetectsNativeResizeAndRebuildsOnResizeSurface)
{
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto original = context->QuerySurface(surface);
    ASSERT_EQ(original.status, PresentationStatus::READY);
    for (uint32_t i = 0; i < 3; ++i) {
        const auto queried = context->QuerySurface(surface);
        ASSERT_EQ(queried.status, PresentationStatus::READY);
        EXPECT_EQ(queried.configuration.revision, original.configuration.revision);
    }
    windows[0]->Resize(128, 80);
    const auto resizedQuery = context->QuerySurface(surface);
    EXPECT_EQ(resizedQuery.status, PresentationStatus::OUT_OF_DATE);
    EXPECT_EQ(resizedQuery.configuration.extent.width, 128u);
    EXPECT_EQ(resizedQuery.configuration.extent.height, 80u);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->ResizeSurface(surface, 128, 80)));
    const auto updated = context->QuerySurface(surface);
    ASSERT_EQ(updated.status, PresentationStatus::READY);
    EXPECT_EQ(updated.configuration.extent.width, 128u);
    EXPECT_EQ(updated.configuration.extent.height, 80u);
    EXPECT_GT(updated.configuration.revision, original.configuration.revision);
    const std::array<SurfaceHandle, 1> list{surface};
    EXPECT_EQ(RenderSurfaces(list), 1u);
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanCorePresentationReusesPerImageSemaphoresAndRetiresOldGenerations)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan core WSI compatibility";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.deviceFunctions.vkReleaseSwapchainImagesEXT = nullptr;
    const auto surface                                = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const uint32_t                     frameCount = 9u;
    const std::array<SurfaceHandle, 1> list{surface};
    for (uint32_t frame = 0; frame < frameCount; ++frame)
        ASSERT_TRUE(Until([&] { return RenderSurfaces(list) == 1; }));
    ASSERT_TRUE(Until([&] { return completedCount == frameCount && probe.presented.size() == frameCount; }));
    std::map<uint32_t, VkSemaphore> perImage;
    for (const auto &present : probe.presented) {
        const auto found = perImage.emplace(present.image, present.semaphore).first;
        EXPECT_EQ(found->second, present.semaphore);
    }
    EXPECT_GT(probe.presented.size(), perImage.size());
    EXPECT_EQ(probe.presentExtensions, 0U);
    windows.front()->Resize(128, 80);
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::OUT_OF_DATE);
    ASSERT_TRUE(Until([&] {
        return std::holds_alternative<FrameOperationComplete>(context->ResizeSurface(surface, 128, 80));
    }));
    EXPECT_EQ(probe.createdSwapchains, 2U);
    EXPECT_EQ(probe.destroyedSwapchains, 0U);
    EXPECT_EQ(probe.queueDrains, 0U);
    for (uint32_t frame = 0; frame < frameCount; ++frame)
        ASSERT_TRUE(Until([&] { return RenderSurfaces(list) == 1; }));
    ASSERT_TRUE(Until([&] { return completedCount == frameCount * 2 && probe.destroyedSwapchains == 1; }));
    EXPECT_EQ(probe.queueDrains, 0U);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
    EXPECT_EQ(probe.destroyedSwapchains, 2U);
    EXPECT_EQ(probe.queueDrains, 1U);
}

TEST_P(VulkanFrameOutputs, VulkanCoreAbandonRecreatesWithoutPresentingTheUnusedImage)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan core WSI compatibility";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.deviceFunctions.vkReleaseSwapchainImagesEXT = nullptr;
    const auto surface                                = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto acq = AcquireReady(surface);
    ASSERT_EQ(acq.status, PresentationStatus::READY);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->AbandonSurface(surface, acq.acquired.acquireSerial)));
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::OUT_OF_DATE);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->ResizeSurface(surface, 96, 64)));
    EXPECT_TRUE(probe.presented.empty());
    EXPECT_EQ(probe.queueDrains, 0U);
    EXPECT_EQ(probe.createdSwapchains, 2U);
    const std::array<SurfaceHandle, 1> list{surface};
    ASSERT_TRUE(Until([&] { return RenderSurfaces(list) == 1; }));
    ASSERT_TRUE(Until([&] { return completedCount == 1 && !probe.presented.empty(); }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanCoreResizeQueryFailureDoesNotRetireTheLiveSwapchain)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan core WSI compatibility";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.deviceFunctions.vkReleaseSwapchainImagesEXT = nullptr;
    const auto surface                                = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    probe.capsResult  = VK_ERROR_OUT_OF_HOST_MEMORY;
    const auto failed = context->ResizeSurface(surface, 128, 80);
    ASSERT_TRUE(std::holds_alternative<FrameError>(failed));
    EXPECT_EQ(std::get<FrameError>(failed).cause.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_EQ(probe.createdSwapchains, 1U);
    EXPECT_EQ(probe.destroyedSwapchains, 0U);
    probe.capsResult = VK_SUCCESS;
    windows.front()->Resize(128, 80);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->ResizeSurface(surface, 128, 80)));
    EXPECT_EQ(probe.createdSwapchains, 2U);
    const std::array<SurfaceHandle, 1> list{surface};
    ASSERT_TRUE(Until([&] { return RenderSurfaces(list) == 1; }));
    ASSERT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(FrameOutputsRaster, UnusedAcquiredSurfaceCanAbandonWhileAnotherSurfaceSubmits)
{
    const auto unused = AddSurface();
    const auto used   = AddSurface();
    ASSERT_TRUE(unused.IsValid() && used.IsValid());
    const auto slot = Begin();
    const auto acq0 = AcquireReady(unused);
    const auto acq1 = AcquireReady(used);
    ASSERT_EQ(acq0.status, PresentationStatus::READY);
    ASSERT_EQ(acq1.status, PresentationStatus::READY);

    // Abandoning the unused surface invalidates its acquired image handle while the second surface submits normally.
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->AbandonSurface(unused, acq0.acquired.acquireSerial)));
    {
        FrameGraphBuilder staleBuilder;
        const auto        staleImport = staleBuilder.Import(MakeSurfaceGraphImage(unused, acq0.acquired));
        ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(staleImport));
        FrameRasterPass stalePass;
        stalePass.color = std::get<GraphImageHandle>(staleImport);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(staleBuilder.Raster(stalePass)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(staleBuilder.Export(stalePass.color)));
        auto staleGraph = std::get<std::shared_ptr<const FrozenFrameGraph>>(staleBuilder.Freeze());
        const auto staleCompile = frameContext->Compile(slot, std::move(staleGraph));
        ASSERT_TRUE(std::holds_alternative<FrameError>(staleCompile));
        EXPECT_EQ(std::get<FrameError>(staleCompile).code, FrameErrorCode::STALE_LEASE);
    }

    FrameGraphBuilder builder;
    const auto        target = builder.Import(MakeSurfaceGraphImage(used, acq1.acquired));
    ASSERT_TRUE(std::holds_alternative<GraphImageHandle>(target));
    FrameRasterPass pass;
    pass.color = std::get<GraphImageHandle>(target);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(pass.color)));
    auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    auto recorded = Record(slot, std::move(graph));
    ASSERT_TRUE(recorded);
    const std::array<SurfacePresentItem, 1> presents{{{used, acq1.acquired.acquireSerial}}};
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recorded, presents)));
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(unused)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(used)));
}

TEST_P(VulkanFrameOutputs, VulkanStableFrameQueriesCapabilitiesWithoutEnumeratingOptions)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan surface capability queries";
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    EXPECT_EQ(probe.capsQueries, 1u);
    const std::array<SurfaceHandle, 1> list{surface};
    EXPECT_EQ(RenderSurfaces(list), 1u);
    EXPECT_EQ(probe.capsQueries, 2u);
    EXPECT_EQ(probe.formatQueries, 0u);
    EXPECT_EQ(probe.modeQueries, 0u);
    ASSERT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanCheckedSurfaceAllowsCorePresentationWithoutReleaseExtension)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan presentation capability";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.deviceFunctions.vkReleaseSwapchainImagesEXT = nullptr;
    const auto surface                                = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto queried = context->QuerySurface(surface);
    EXPECT_EQ(queried.status, PresentationStatus::READY);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanSurfaceQueryPreservesErrorsAndRejectsUnsupportedConfiguration)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan surface capability queries";
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    for (const auto error : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_DEVICE_LOST}) {
        probe.capsResult   = error;
        const auto queried = context->QuerySurface(surface);
        EXPECT_EQ(queried.error.nativeCode, error);
        EXPECT_NE(queried.status, PresentationStatus::READY);
        EXPECT_EQ(queried.configuration.extent.width, 0u);
    }
    probe.capsResult = VK_SUCCESS;
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    probe.changeCaps       = [](auto &caps) { caps.supportedUsageFlags &= ~VK_IMAGE_USAGE_TRANSFER_DST_BIT; };
    const auto unsupported = context->QuerySurface(surface);
    EXPECT_EQ(unsupported.status, PresentationStatus::FAILED);
    EXPECT_EQ(unsupported.error.code, GpuErrorCode::UNSUPPORTED);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanTryResizeRequeriesAndCachesOptions)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan surface query";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    SwapChainPtr       native = CreateRawSwapChain();
    ASSERT_TRUE(native);
    EXPECT_EQ(probe.formatQueries, 2u);
    EXPECT_EQ(native->TryResize(96, 64).status, PresentationStatus::READY);
    EXPECT_EQ(probe.formatQueries, 4u);
    EXPECT_EQ(probe.modeQueries, 4u);
    for (uint32_t query = 0; query < 2; ++query) {
        EXPECT_EQ(native->QuerySurface().status, PresentationStatus::READY);
        EXPECT_EQ(probe.formatQueries, 4u);
        EXPECT_EQ(probe.modeQueries, 4u);
    }
}

TEST_P(VulkanFrameOutputs, VulkanCapabilitiesTrackTransformAndNativeExtent)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan surface capability queries";
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto original = context->QuerySurface(surface);
    ASSERT_EQ(original.status, PresentationStatus::READY);
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.changeCaps = [](auto &caps) { caps.supportedTransforms |= VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR; };
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    probe.changeCaps = [](auto &caps) {
        caps.supportedTransforms |= VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
        caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
    };
    const auto rotated = context->QuerySurface(surface);
    EXPECT_EQ(rotated.status, PresentationStatus::OUT_OF_DATE);
    EXPECT_EQ(rotated.configuration.transform, SurfaceTransform::ROTATE_90);
    EXPECT_EQ(rotated.configuration.extent.width, original.configuration.extent.width);
    EXPECT_EQ(rotated.configuration.revision, original.configuration.revision);
    probe.changeCaps = [](auto &caps) { caps.currentExtent = {UINT32_MAX, UINT32_MAX}; };
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    windows[0]->Resize(128, 80);
    const auto resized = context->QuerySurface(surface);
    EXPECT_EQ(resized.status, PresentationStatus::OUT_OF_DATE);
    EXPECT_EQ(resized.configuration.extent.width, 128u);
    EXPECT_EQ(resized.configuration.extent.height, 80u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanSuboptimalKeepsImageAndDoesNotRebuildUnchangedConfiguration)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan suboptimal acquisition";
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.acquireSuboptimal = true;
    probe.reverseFormats    = true;
    const auto                         original = context->QuerySurface(surface);
    const std::array<SurfaceHandle, 1> list{surface};
    for (uint32_t frame = 1; frame <= 3; ++frame) {
        EXPECT_EQ(RenderSurfaces(list), 1u);
        ASSERT_TRUE(Until([&] { return completedCount == frame && probe.presented.size() >= frame; }));
    }
    EXPECT_EQ(probe.createdSwapchains, 0u);
    EXPECT_EQ(context->QuerySurface(surface).configuration.revision, original.configuration.revision);
    EXPECT_EQ(probe.formatQueries, 6u);
    EXPECT_EQ(probe.modeQueries, 6u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanSuboptimalPresentInvalidatesOptionsOnce)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan presentation options";
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.presentSuboptimal = true;
    const std::array<SurfaceHandle, 1> list{surface};
    EXPECT_EQ(RenderSurfaces(list), 1u);
    ASSERT_TRUE(Until([&] { return completedCount == 1 && probe.presented.size() == 1; }));
    EXPECT_EQ(probe.formatQueries, 0u);
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    EXPECT_EQ(probe.formatQueries, 2u);
    EXPECT_EQ(probe.modeQueries, 2u);
    EXPECT_EQ(context->QuerySurface(surface).status, PresentationStatus::READY);
    EXPECT_EQ(probe.formatQueries, 2u);
    EXPECT_EQ(probe.createdSwapchains, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(VulkanFrameOutputs, VulkanChangedOptionsStayInvalidUntilRestoredAndAcquisitionCanRetire)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan presentation options";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    SwapChainPtr       native = CreateRawSwapChain();
    ASSERT_TRUE(native);
    probe.acquireSuboptimal = true;
    const auto original     = native->QuerySurface();
    for (uint32_t option = 0; option < 3; ++option) {
        SwapChainAcquireResult acquired;
        ASSERT_TRUE(Until([&] {
            acquired = native->TryAcquireFrame(0);
            return acquired.status != PresentationStatus::BUSY;
        }));
        ASSERT_EQ(acquired.status, PresentationStatus::READY);
        ASSERT_NE(acquired.frame.serial, 0u);
        if (option < 2) {
            probe.changeFormats = [option, format = original.configuration.format](auto &count, auto *formats) {
                count = 1;
                if (option == 0)
                    formats[0] = {format == PixelFormat::RGBA8_UNORM ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
                else
                    formats[0] = {format == PixelFormat::BGRA8_UNORM ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT};
            };
        } else {
            probe.changeModes = [](auto &count, auto *modes) {
                count    = 1;
                modes[0] = VK_PRESENT_MODE_FIFO_KHR;
            };
        }
        for (uint32_t query = 0; query < 2; ++query) {
            const auto changed = native->QuerySurface();
            const auto expected =
                option == 2 && probe.createdPresentMode == VK_PRESENT_MODE_FIFO_KHR ? PresentationStatus::READY : PresentationStatus::OUT_OF_DATE;
            EXPECT_EQ(changed.status, expected);
            EXPECT_EQ(changed.configuration.revision, original.configuration.revision);
        }
        EXPECT_EQ(native->TryResize(96, 64).status, PresentationStatus::BUSY);
        probe.changeFormats = {};
        probe.changeModes   = {};
        EXPECT_EQ(native->QuerySurface().status, PresentationStatus::READY);
        const auto queries = probe.formatQueries;
        EXPECT_EQ(native->QuerySurface().status, PresentationStatus::READY);
        EXPECT_EQ(probe.formatQueries, queries);
        ASSERT_TRUE(Until([&] { return native->RetireFrame(acquired.frame.serial, true).status == FenceStatus::SIGNALED; }));
    }
    EXPECT_EQ(native->TryClose().status, PresentationStatus::READY);
}

TEST_P(VulkanFrameOutputs, VulkanInvalidatedNegotiationRetriesErrorsAndIncomplete)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan presentation options";
    SwapChainPtr native = CreateRawSwapChain();
    ASSERT_TRUE(native);
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    probe.acquireSuboptimal = true;
    SwapChainAcquireResult acquired;
    ASSERT_TRUE(Until([&] {
        acquired = native->TryAcquireFrame(0);
        return acquired.status != PresentationStatus::BUSY;
    }));
    ASSERT_EQ(acquired.status, PresentationStatus::READY);
    for (auto *result : {&probe.formatResult, &probe.modeResult}) {
        for (const auto error : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_DEVICE_LOST}) {
            *result            = error;
            const auto queried = native->QuerySurface();
            EXPECT_NE(queried.status, PresentationStatus::READY);
            EXPECT_EQ(queried.error.nativeCode, error);
            EXPECT_EQ(queried.configuration.extent.width, 0u);
        }
        *result = VK_SUCCESS;
    }
    for (auto *incomplete : {&probe.formatIncomplete, &probe.modeIncomplete}) {
        *incomplete = true;
        EXPECT_EQ(native->QuerySurface().status, PresentationStatus::BUSY);
        *incomplete = false;
    }
    EXPECT_EQ(native->QuerySurface().status, PresentationStatus::READY);
    const auto queries = probe.formatQueries;
    EXPECT_EQ(native->QuerySurface().status, PresentationStatus::READY);
    EXPECT_EQ(probe.formatQueries, queries);
    ASSERT_TRUE(Until([&] { return native->RetireFrame(acquired.frame.serial, true).status == FenceStatus::SIGNALED; }));
    EXPECT_EQ(native->TryClose().status, PresentationStatus::READY);
}

TEST_P(VulkanFrameOutputs, VulkanOutOfDateRecreatesWithFullNegotiationThenReturnsToCheapQueries)
{
    if (GetParam() == 2)
        GTEST_SKIP() << "Vulkan presentation options";
    VulkanSurfaceProbe probe(*static_cast<VulkanDevice *>(device));
    SwapChainPtr       native = CreateRawSwapChain();
    ASSERT_TRUE(native);
    EXPECT_EQ(probe.formatQueries, 2u);
    EXPECT_EQ(probe.modeQueries, 2u);
    const auto original    = native->QuerySurface();
    probe.acquireOutOfDate = true;
    const auto acquired    = native->TryAcquireFrame(0);
    EXPECT_EQ(acquired.status, PresentationStatus::OUT_OF_DATE);
    EXPECT_EQ(acquired.frame.serial, 0u);
    EXPECT_EQ(native->QuerySurface().status, PresentationStatus::OUT_OF_DATE);
    EXPECT_EQ(probe.formatQueries, 4u);
    probe.acquireOutOfDate = false;
    EXPECT_EQ(native->TryResize(96, 64).status, PresentationStatus::READY);
    EXPECT_EQ(probe.formatQueries, 6u);
    EXPECT_EQ(probe.modeQueries, 6u);
    const auto recreated = native->QuerySurface();
    EXPECT_EQ(recreated.status, PresentationStatus::READY);
    EXPECT_GT(recreated.configuration.revision, original.configuration.revision);
    EXPECT_EQ(probe.formatQueries, 6u);
    EXPECT_EQ(native->TryClose().status, PresentationStatus::READY);
}

TEST_P(FrameOutputs, TwoSurfacePresentAndIndependentDestroy)
{
    const auto first  = AddSurface();
    const auto second = AddSurface();
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    const std::array<SurfaceHandle, 2> both{first, second};
    EXPECT_EQ(RenderSurfaces(both), 2u);
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(first)));
    EXPECT_NE(context->QuerySurface(first).status, PresentationStatus::READY);
    const std::array<SurfaceHandle, 1> remaining{second};
    EXPECT_EQ(RenderSurfaces(remaining), 1u);
    EXPECT_TRUE(Until([&] { return completedCount == 2; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(second)));
}

TEST_P(FrameOutputs, ResizeRejectedWhileAcquireIsActiveAndMinimizedExtentRejected)
{
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto acq = AcquireReady(surface);
    ASSERT_EQ(acq.status, PresentationStatus::READY);
    const auto whileActive = context->ResizeSurface(surface, 128, 80);
    ASSERT_TRUE(std::holds_alternative<FrameError>(whileActive));
    EXPECT_EQ(std::get<FrameError>(whileActive).code, FrameErrorCode::INVALID_STATE);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->AbandonSurface(surface, acq.acquired.acquireSerial)));
    const auto zeroResize = context->ResizeSurface(surface, 0, 0);
    ASSERT_TRUE(std::holds_alternative<FrameError>(zeroResize));
    EXPECT_EQ(std::get<FrameError>(zeroResize).code, FrameErrorCode::INVALID_ARGUMENT);
    windows[0]->Resize(128, 80);
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->ResizeSurface(surface, 128, 80)));
    const auto queried = context->QuerySurface(surface);
    ASSERT_EQ(queried.status, PresentationStatus::READY);
    EXPECT_EQ(queried.configuration.extent.width, 128u);
    EXPECT_EQ(queried.configuration.extent.height, 80u);
    const std::array<SurfaceHandle, 1> list{surface};
    EXPECT_EQ(RenderSurfaces(list), 1u);
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(FrameOutputs, CompileFailureAllowsAbandonAndCleanSurfaceDestroy)
{
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto slot = Begin();
    const auto acq  = AcquireReady(surface);
    ASSERT_EQ(acq.status, PresentationStatus::READY);
    const std::array<AcquiredSurfaceItem, 1> items{{{surface, acq.acquired}}};
    auto                                     graph = GraphForSurfaces(items);
    ASSERT_TRUE(graph);
    auto data = graph->GetData();
    data.passes.emplace_back(FrameComputePass{});
    auto invalid = std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data));
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->Compile(slot, invalid)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->AbandonSurface(surface, acq.acquired.acquireSerial)));
    invalid.reset();
    graph.reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(frameContext->Discard(slot)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(FrameOutputs, MissingPresentRejectsSubmissionAndRetainsRecording)
{
    const auto first  = AddSurface();
    const auto second = AddSurface();
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    const auto slot = Begin();
    const auto acq0 = AcquireReady(first);
    const auto acq1 = AcquireReady(second);
    ASSERT_EQ(acq0.status, PresentationStatus::READY);
    ASSERT_EQ(acq1.status, PresentationStatus::READY);
    const std::array<AcquiredSurfaceItem, 2> items{{{first, acq0.acquired}, {second, acq1.acquired}}};
    auto                                     recorded = Record(slot, GraphForSurfaces(items));
    ASSERT_TRUE(recorded);

    // Submitting without presents or missing one of the two imported surfaces must reject and preserve recording.
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(frameContext->Submit(recorded)));
    ASSERT_TRUE(recorded);
    const std::array<SurfacePresentItem, 1> partial{{{first, acq0.acquired.acquireSerial}}};
    const auto                              rejected = frameContext->Submit(recorded, partial);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(rejected));
    EXPECT_EQ(std::get<SubmissionRejected>(rejected).error.code, FrameErrorCode::INVALID_ARGUMENT);
    ASSERT_TRUE(recorded);

    const std::array<SurfacePresentItem, 2> both{{{first, acq0.acquired.acquireSerial}, {second, acq1.acquired.acquireSerial}}};
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recorded, both)));
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(first)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(second)));
}

TEST_P(FrameOutputs, NativeAcquireFailurePreservesErrorAndOtherSurfaceProgresses)
{
    const auto first  = AddSurface();
    const auto second = AddSurface();
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    SurfaceAcquireResult acquired;
    int64_t              expected = 0;
    if (GetParam() == 2) {
        auto      &functions = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved     = functions;
        functions.removed    = [](ID3D12Device *) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
        acquired             = context->AcquireSurface(first, 0);
        functions            = saved;
        expected             = DXGI_ERROR_DEVICE_REMOVED;
    } else {
        auto      &functions            = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved                = functions;
        functions.vkAcquireNextImageKHR = [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *) -> VkResult {
            return VK_ERROR_SURFACE_LOST_KHR;
        };
        acquired  = context->AcquireSurface(first, 0);
        functions = saved;
        expected  = VK_ERROR_SURFACE_LOST_KHR;
    }
    if (GetParam() == 2) {
        EXPECT_EQ(acquired.error.code, GpuErrorCode::DEVICE_LOST);
        EXPECT_EQ(acquired.error.nativeCode, expected);
        EXPECT_EQ(context->AcquireSurface(second, 0).error.code, GpuErrorCode::DEVICE_LOST);
        return;
    }
    EXPECT_EQ(acquired.status, PresentationStatus::SURFACE_LOST);
    EXPECT_EQ(acquired.error.nativeCode, expected);
    const std::array<SurfaceHandle, 1> other{second};
    EXPECT_EQ(RenderSurfaces(other), 1u);
    EXPECT_TRUE(Until([&] { return completedCount == 1; }));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(first)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(second)));
}

TEST_P(FrameOutputs, NativePresentRetryDoesNotConsumeTheAcquiredFrame)
{
    SwapChainPtr native = CreateRawSwapChain();
    ASSERT_TRUE(native);
    SwapChainAcquireResult acquired;
    ASSERT_TRUE(Until([&] {
        acquired = native->TryAcquireFrame(0);
        return acquired.status != PresentationStatus::BUSY;
    }));
    ASSERT_EQ(acquired.status, PresentationStatus::READY);
    if (GetParam() == 2) {
        auto      &functions = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved     = functions;
        functions.present    = [](IDXGISwapChain *, UINT, UINT flags) -> HRESULT {
            EXPECT_NE(flags & DXGI_PRESENT_DO_NOT_WAIT, 0u);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        };
        EXPECT_EQ(native->TryPresentFrame(acquired.frame.serial, true).status, PresentationStatus::BUSY);
        functions = saved;
    } else {
        auto      &functions        = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved            = functions;
        functions.vkQueuePresentKHR = [](VkQueue, const VkPresentInfoKHR *) -> VkResult { return VK_ERROR_OUT_OF_HOST_MEMORY; };
        const auto failed           = native->TryPresentFrame(acquired.frame.serial, true);
        EXPECT_EQ(failed.status, PresentationStatus::BUSY);
        EXPECT_EQ(failed.error.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
        functions = saved;
    }
    ASSERT_TRUE(Until([&] { return native->RetireFrame(acquired.frame.serial, true).status == FenceStatus::SIGNALED; }));
    EXPECT_EQ(native->TryClose().status, PresentationStatus::READY);
}

TEST_P(FrameOutputs, NativeResizeFailurePreservesErrorAndStillCloses)
{
    const auto           surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    FrameOperationResult resized;
    int64_t              expected = 0;
    if (GetParam() == 2) {
        auto      &functions    = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved        = functions;
        functions.resizeBuffers = [](IDXGISwapChain *, UINT, UINT, UINT, DXGI_FORMAT, UINT) -> HRESULT { return E_OUTOFMEMORY; };
        resized                 = context->ResizeSurface(surface, 96, 64);
        functions               = saved;
        expected                = E_OUTOFMEMORY;
    } else {
        auto      &functions           = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved               = functions;
        functions.vkCreateSwapchainKHR = [](VkDevice, const VkSwapchainCreateInfoKHR *, const VkAllocationCallbacks *, VkSwapchainKHR *) -> VkResult {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        };
        resized   = context->ResizeSurface(surface, 96, 64);
        functions = saved;
        expected  = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    ASSERT_TRUE(std::holds_alternative<FrameError>(resized));
    EXPECT_EQ(std::get<FrameError>(resized).cause.code, GpuErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(std::get<FrameError>(resized).cause.nativeCode, expected);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySurface(surface)));
}

TEST_P(FrameOutputs, NoOutputUploadStillUsesTheSameBackend)
{
    const auto slot   = Begin();
    const auto source = CreateBackendBuffer(*context, 16, BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
    const auto target = CreateBackendBuffer(*context, 16, BufferUsageFlagBit::TRANSFER_DST, MemoryType::GPU_TO_CPU);
    ASSERT_TRUE(source.IsValid() && target.IsValid());
    const std::array<uint32_t, 4> expected{11, 22, 33, 44};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(source, 0, std::as_bytes(std::span{expected}))));
    FrameGraphBuilder builder;
    const auto        src =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, source, CopyBufferState::HOST_WRITE, CopyBufferState::COPY_SOURCE, true));
    const auto dst =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, target, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({src, dst, 0, 0, 16})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({dst, 0, 16})));
    auto frozen = builder.Freeze();
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    auto recorded = Record(slot, std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen));
    ASSERT_TRUE(recorded);
    const std::array<ReadbackRequest, 1> readbacks{MakeBufferReadback(target, 16)};
    EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(frameContext->Submit(recorded, {}, readbacks)));
    ASSERT_TRUE(Until([&] { return completedCount == 1; }));
    const auto bytes = TakeReadbackBytes(*frameContext);
    ASSERT_EQ(bytes.size(), sizeof(expected));
    EXPECT_EQ(std::memcmp(bytes.data(), expected.data(), sizeof(expected)), 0);
}

TEST_P(FrameOutputs, AcquireFailurePreservesOtherOutputOffscreenAndCopySubmission)
{
    VerifySkippedOutputSubmission(false);
}

TEST_P(FrameOutputs, AllAcquiresFailButOffscreenAndCopyStillSubmit)
{
    VerifySkippedOutputSubmission(true);
}

TEST_P(FrameOutputs, DeviceLostSubmissionRejectsAndNeverPresents)
{
    const auto surface = AddSurface();
    ASSERT_TRUE(surface.IsValid());
    const auto slot = Begin();
    const auto acq  = AcquireReady(surface);
    ASSERT_EQ(acq.status, PresentationStatus::READY);
    const std::array<AcquiredSurfaceItem, 1> items{{{surface, acq.acquired}}};
    auto                                     recorded = Record(slot, GraphForSurfaces(items));
    ASSERT_TRUE(recorded);
    const std::array<SurfacePresentItem, 1> presents{{{surface, acq.acquired.acquireSerial}}};
    FrameSubmitResult                       submitted;
    bool                                    presentedCalled = false;
    if (GetParam() == 2) {
        auto      &functions = const_cast<D3D12Functions &>(static_cast<D3D12Device *>(device)->GetFunctions());
        const auto saved     = functions;
        functions.signal     = [](ID3D12CommandQueue *, ID3D12Fence *, UINT64) -> HRESULT {
            return DXGI_ERROR_DEVICE_REMOVED;
        };
        submitted = frameContext->Submit(recorded, presents);
        functions = saved;
    } else {
        static bool *gPresentedPtr = nullptr;
        gPresentedPtr              = &presentedCalled;
        auto      &functions       = const_cast<VulkanDeviceFunctions &>(static_cast<VulkanDevice *>(device)->GetDeviceFn());
        const auto saved           = functions;
        functions.vkQueueSubmit2   = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) -> VkResult { return VK_ERROR_DEVICE_LOST; };
        functions.vkQueuePresentKHR = [](VkQueue, const VkPresentInfoKHR *) -> VkResult {
            if (gPresentedPtr)
                *gPresentedPtr = true;
            return VK_SUCCESS;
        };
        submitted     = frameContext->Submit(recorded, presents);
        functions     = saved;
        gPresentedPtr = nullptr;
    }
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitted));
    EXPECT_EQ(std::get<SubmissionRejected>(submitted).error.code, FrameErrorCode::DEVICE_LOST);
    recorded.reset();
    EXPECT_FALSE(presentedCalled);
    EXPECT_TRUE(std::holds_alternative<FrameError>(frameContext->BeginSlot()));
}

INSTANTIATE_TEST_SUITE_P(NativeCompilers, FrameOutputs, testing::Values(0u, 2u));
INSTANTIATE_TEST_SUITE_P(NativeCompilers, FrameOutputsRaster, testing::Values(0u, 1u, 2u));
INSTANTIATE_TEST_SUITE_P(VulkanWsi, VulkanFrameOutputs, testing::Values(0u));
