#pragma once

#include <aurora/backend/IRenderBackend.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace sky::aurora {

    struct MockRenderBackendConfig {
        API                 api                  = API::VULKAN;
        AdapterInfo         adapter              = {0, 0x10DEu, 0x0001u, AdapterType::VIRTUAL, 4ull * 1024 * 1024 * 1024, "MockAdapter"};
        BackendCapabilities capabilities         = []() {
            BackendCapabilities caps;
            caps.maxThreads                  = 4;
            caps.maxPushConstantBytes        = 128;
            caps.maxBindlessResources        = 4096;
            caps.maxBindlessSamplers         = 256;
            caps.bindless                    = BindlessCapability::DESCRIPTOR_INDEXING;
            caps.anisotropyEnable            = true;
            caps.supportsTransientHeapAliasing = true;
            caps.supportsMemoryless          = true;
            caps.supportsTileLocalRead       = true;
            caps.supportsAsyncCompute        = true;
            caps.supportsTransferQueue       = true;
            return caps;
        }();
        bool autoCompleteOnSubmit = false;
    };

    struct MockSubmittedFrame {
        uint64_t serial        = 0;
        uint64_t graphId       = 0;
        uint32_t livePassCount = 0;
        uint32_t readbackCount = 0;
    };

    struct MockLiveResourceCounts {
        uint32_t buffers  = 0;
        uint32_t images   = 0;
        uint32_t samplers = 0;
        uint32_t shaders  = 0;
        uint32_t surfaces = 0;
        uint32_t bindless = 0;
    };

    // Deterministic CPU implementation of IRenderBackend for headless unit and concurrency tests.
    class MockRenderBackend final : public IRenderBackend {
    public:
        explicit MockRenderBackend(MockRenderBackendConfig config = {});
        ~MockRenderBackend() override = default;

        API                        GetAPI() const noexcept override;
        const AdapterInfo         &GetAdapterInfo() const noexcept override;
        const BackendCapabilities &GetCapabilities() const noexcept override;
        uint32_t                   GetDeviceEpoch() const noexcept override;
        PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override;

        std::variant<FrameError, BufferHandle>  CreateBuffer(const BackendBufferDesc &desc) noexcept override;
        FrameOperationResult                    DestroyBuffer(BufferHandle handle) noexcept override;

        std::variant<FrameError, ImageHandle>   CreateImage(const BackendImageDesc &desc) noexcept override;
        FrameOperationResult                    DestroyImage(ImageHandle handle) noexcept override;

        std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept override;
        FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept override;

        std::variant<FrameError, ShaderHandle>  CreateShader(const BackendShaderDesc &desc) noexcept override;
        FrameOperationResult                    DestroyShader(ShaderHandle handle) noexcept override;

        std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept override;
        FrameOperationResult                    ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept override;
        FrameOperationResult                    DestroySurface(SurfaceHandle handle) noexcept override;

        std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind) noexcept override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept override;
        FrameOperationResult                     UnregisterBindless(BindlessHandle handle) noexcept override;

        std::variant<FrameError, uint64_t> SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept override;

        std::variant<FrameError, uint64_t>
        ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {}) noexcept override;

        uint64_t                       PollCompletedSerial() const noexcept override;
        std::vector<CompletedReadback> ConsumeCompletedReadbacks() noexcept override;
        void                           SetWakeupCallback(std::function<void()> callback) override;
        void                           WaitIdle() noexcept override;

        // Deterministic test control and inspection hooks.
        void                           CompleteUpTo(uint64_t serial) noexcept;
        void                           InjectDeviceLost(std::string reason = "Injected mock device loss");
        void                           ResetDeviceEpoch() noexcept;
        bool                           IsDeviceLost() const noexcept;
        uint64_t                       GetLastSubmittedSerial() const noexcept;
        MockLiveResourceCounts         GetLiveResourceCounts() const noexcept;
        std::vector<MockSubmittedFrame> GetSubmittedFrames() const;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockBuffer(BufferHandle handle) const noexcept;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockImage(ImageHandle handle) const noexcept;

    private:
        template <class Payload>
        struct Slot {
            uint32_t generation = 1;
            uint32_t epoch      = 0;
            bool     alive      = false;
            Payload  payload{};
        };

        template <class Tag, class Payload>
        struct SlotTable {
            std::vector<Slot<Payload>> slots;
            std::vector<uint32_t>      freeList;
            uint32_t                   aliveCount = 0;

            BackendHandle<Tag> Allocate(uint32_t epoch, Payload payload)
            {
                uint32_t idx = 0;
                if (!freeList.empty()) {
                    idx = freeList.back();
                    freeList.pop_back();
                } else {
                    idx = static_cast<uint32_t>(slots.size());
                    slots.emplace_back();
                }
                auto &slot   = slots[idx];
                slot.alive   = true;
                slot.epoch   = epoch;
                slot.payload = std::move(payload);
                ++aliveCount;
                return BackendHandle<Tag>{idx, slot.generation, epoch};
            }

            Slot<Payload> *Find(BackendHandle<Tag> handle, uint32_t currentEpoch) noexcept
            {
                if (!handle.IsValid() || handle.epoch != currentEpoch || handle.index >= slots.size())
                    return nullptr;
                auto &slot = slots[handle.index];
                if (!slot.alive || slot.generation != handle.generation || slot.epoch != currentEpoch)
                    return nullptr;
                return &slot;
            }

            const Slot<Payload> *Find(BackendHandle<Tag> handle, uint32_t currentEpoch) const noexcept
            {
                if (!handle.IsValid() || handle.epoch != currentEpoch || handle.index >= slots.size())
                    return nullptr;
                const auto &slot = slots[handle.index];
                if (!slot.alive || slot.generation != handle.generation || slot.epoch != currentEpoch)
                    return nullptr;
                return &slot;
            }

            bool Destroy(BackendHandle<Tag> handle, uint32_t currentEpoch) noexcept
            {
                auto *slot = Find(handle, currentEpoch);
                if (!slot)
                    return false;
                slot->alive   = false;
                slot->payload = {};
                slot->generation = slot->generation == UINT32_MAX ? 1u : slot->generation + 1u;
                freeList.push_back(handle.index);
                --aliveCount;
                return true;
            }

            void Clear() noexcept
            {
                slots.clear();
                freeList.clear();
                aliveCount = 0;
            }
        };

        struct MockBuffer {
            BackendBufferDesc    desc;
            std::vector<uint8_t> storage;
        };

        struct MockImage {
            BackendImageDesc     desc;
            std::vector<uint8_t> storage;
        };

        struct MockSampler {
            BackendSamplerDesc desc;
        };

        struct MockShader {
            ShaderReflection reflection;
        };

        struct MockSurface {
            BackendSurfaceDesc desc;
        };

        struct MockBindlessEntry {
            BindlessResourceKind kind    = BindlessResourceKind::END;
            uint32_t             resIdx  = UINT32_MAX;
            uint32_t             resGen  = 0;
            uint32_t             slotGen = 1;
            bool                 alive   = false;
        };

        FrameError MakeDeviceLostError() const;
        void       PromoteCompletedReadbacksLocked(uint64_t serial);

        MockRenderBackendConfig                       config;
        mutable std::mutex                            mutex;
        uint32_t                                      deviceEpoch     = 1;
        bool                                          deviceLost      = false;
        std::string                                   deviceLostReason;
        uint64_t                                      submittedSerial = 0;
        uint64_t                                      completedSerial = 0;
        SlotTable<BufferHandleTag, MockBuffer>        buffers;
        SlotTable<ImageHandleTag, MockImage>          images;
        SlotTable<SamplerHandleTag, MockSampler>      samplers;
        SlotTable<ShaderHandleTag, MockShader>        shaders;
        SlotTable<SurfaceHandleTag, MockSurface>      surfaces;
        std::vector<MockBindlessEntry>                bindlessSlots;
        std::vector<uint32_t>                         bindlessFreeList;
        uint32_t                                      aliveBindless = 0;
        std::vector<MockSubmittedFrame>               submittedFrames;
        std::vector<CompletedReadback>                pendingReadbacks;
        std::vector<CompletedReadback>                readyReadbacks;
        std::function<void()>                         wakeupCallback;
    };

} // namespace sky::aurora
