#pragma once

#include <aurora/backend/IRenderBackend.h>
#include <common/BackendSlotTable.h>
#include <common/BindlessSlotTable.h>
#include <common/FrameUploadArena.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky::aurora {

    struct MockRenderBackendConfig {
        API                 api          = API::VULKAN;
        AdapterInfo         adapter      = {0, 0x10DEu, 0x0001u, AdapterType::VIRTUAL, 4ull * 1024 * 1024 * 1024, "MockAdapter"};
        BackendCapabilities capabilities = []() {
            BackendCapabilities caps;
            caps.maxThreads                    = 4;
            caps.maxPushConstantBytes          = 128;
            caps.maxBindlessResources          = 4096;
            caps.maxBindlessSamplers           = 256;
            caps.bindless                      = BindlessCapability::DESCRIPTOR_INDEXING;
            caps.anisotropyEnable              = true;
            caps.supportsTransientHeapAliasing = true;
            caps.supportsMemoryless            = true;
            caps.supportsTileLocalRead         = true;
            caps.supportsAsyncCompute          = true;
            caps.supportsTransferQueue         = true;
            return caps;
        }();
        uint32_t              inflightFrames           = 2;
        uint64_t              uploadPageBytes          = 64ull * 1024;
        uint64_t              maxUploadBytes           = 16ull * 1024 * 1024;
        uint32_t              trackedResources         = 2048;
        uint32_t              trackedImageSubresources = MAX_FRAME_IMAGE_SUBRESOURCES;
        TransientAliasingMode transientAliasingMode    = TransientAliasingMode::HEAP;
        bool                  autoCompleteOnSubmit     = false;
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
        ~MockRenderBackend() override;

        API                        GetAPI() const noexcept override;
        const AdapterInfo         &GetAdapterInfo() const noexcept override;
        const BackendCapabilities &GetCapabilities() const noexcept override;
        uint32_t                   GetDeviceEpoch() const noexcept override;
        PixelFormatFeatureFlags    GetFormatFeatureFlags(PixelFormat format) const noexcept override;

        std::variant<FrameError, BufferHandle> CreateBuffer(const BackendBufferDesc &desc) noexcept override;
        FrameOperationResult                   DestroyBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept override;

        std::variant<FrameError, ImageHandle> CreateImage(const BackendImageDesc &desc) noexcept override;
        FrameOperationResult                  DestroyImage(ImageHandle handle) noexcept override;

        std::variant<FrameError, SamplerHandle> CreateSampler(const BackendSamplerDesc &desc) noexcept override;
        FrameOperationResult                    DestroySampler(SamplerHandle handle) noexcept override;

        std::variant<FrameError, ShaderHandle> CreateShader(const BackendShaderDesc &desc) noexcept override;
        FrameOperationResult                   DestroyShader(ShaderHandle handle) noexcept override;

        std::optional<BackendBufferDesc>            GetBufferDesc(BufferHandle handle) const noexcept override;
        std::optional<BackendImageDesc>             GetImageDesc(ImageHandle handle) const noexcept override;
        std::optional<BackendSamplerDesc>           GetSamplerDesc(SamplerHandle handle) const noexcept override;
        std::shared_ptr<const ShaderReflection>     GetShaderReflection(ShaderHandle handle) const noexcept override;
        std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override;

        std::variant<FrameError, SurfaceHandle> CreateSurface(const BackendSurfaceDesc &desc) noexcept override;
        SurfaceQueryResult                      QuerySurface(SurfaceHandle handle) const noexcept override;
        SurfaceAcquireResult                    AcquireSurface(SurfaceHandle handle, uint64_t timeoutNs = 1000000) noexcept override;
        FrameOperationResult                    AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept override;
        FrameOperationResult                    ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept override;
        FrameOperationResult                    DestroySurface(SurfaceHandle handle) noexcept override;

        std::variant<FrameError, BindlessHandle> RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept override;
        std::variant<FrameError, BindlessHandle>
        RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset = 0, uint64_t range = 0) noexcept override;
        std::variant<FrameError, BindlessHandle> RegisterBindlessSampler(SamplerHandle sampler) noexcept override;
        FrameOperationResult                     UnregisterBindless(BindlessHandle handle) noexcept override;

        FrameOperationResult                                 TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override;
        FrameOperationResult                                 TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override;
        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override;
        std::variant<FrameError, TrackedImageStateSnapshot>  GetImageState(ImageHandle handle) const noexcept override;
        FrameOperationResult                                 UntrackBuffer(BufferHandle handle) noexcept override;
        FrameOperationResult                                 UntrackImage(ImageHandle handle) noexcept override;

        BeginBackendSlotResult                       BeginFrameSlot() noexcept override;
        std::variant<FrameError, BackendUploadSlice> AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment = 256) noexcept override;
        FrameOperationResult                         DiscardFrameSlot(BackendFrameSlot slot) noexcept override;

        FrameCompileResult   CompileFrame(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override;
        FrameDispatchResult  DispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool = nullptr) noexcept override;
        FrameCollectResult   TryCollectEncode(const EncodingTicket &ticket) noexcept override;
        FrameOperationResult CancelEncode(const EncodingTicket &ticket) noexcept override;
        FrameSubmitResult    SubmitFrame(std::unique_ptr<RecordedFrame>     &recorded,
                                         std::span<const SurfacePresentItem> presents  = {},
                                         std::span<const ReadbackRequest>    readbacks = {}) noexcept override;
        std::variant<FrameError, uint64_t>
        ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks = {}) noexcept override;

        std::variant<FrameError, uint64_t> SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept override;
        size_t                             PollCompletedFrames(std::span<FrameCompletion> destination) noexcept override;
        uint64_t                           PollCompletedSerial() const noexcept override;
        std::vector<CompletedReadback>     ConsumeCompletedReadbacks() noexcept override;
        void                               SetWakeupCallback(std::function<void()> callback) override;
        bool                               SetGpuProfilingEnabled(bool enabled) noexcept override;
        bool                               IsGpuProfilingEnabled() const noexcept override;
        bool                               SetTransientAliasingMode(TransientAliasingMode mode) noexcept override;
        TransientAliasingMode              GetTransientAliasingMode() const noexcept override;
        void                               WaitIdle() noexcept override;

        // Deterministic test control and inspection hooks.
        void                                           CompleteUpTo(uint64_t serial) noexcept;
        void                                           InjectDeviceLost(std::string reason = "Injected mock device loss");
        void                                           ResetDeviceEpoch() noexcept;
        bool                                           IsDeviceLost() const noexcept;
        uint64_t                                       GetLastSubmittedSerial() const noexcept;
        MockLiveResourceCounts                         GetLiveResourceCounts() const noexcept;
        std::vector<MockSubmittedFrame>                GetSubmittedFrames() const;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockBuffer(BufferHandle handle) const noexcept;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockImage(ImageHandle handle) const noexcept;

    private:
        struct MockBuffer {
            BackendBufferDesc             desc;
            std::shared_ptr<std::vector<uint8_t>> storage;
            bool                          internalUploadPage = false;
        };

        struct MockImage {
            BackendImageDesc     desc;
            std::vector<uint8_t> storage;
            bool                 surfaceOwned         = false;
            SurfaceHandle        surfaceHandle;
            uint64_t             surfaceAcquireSerial = 0;
        };

        struct MockSampler {
            BackendSamplerDesc desc;
        };

        struct MockShader {
            std::shared_ptr<const ShaderReflection>     reflection;
            std::shared_ptr<const ShaderParameterTable> parameters;
        };

        struct MockSurfaceAcquire {
            uint64_t    acquireSerial = 0;
            ImageHandle imageHandle;
            bool        submitted     = false;
        };

        struct MockSurface {
            BackendSurfaceDesc              desc;
            uint64_t                        revision          = 1;
            uint64_t                        nextAcquireSerial = 1;
            std::vector<MockSurfaceAcquire> activeAcquires;
        };

        struct MockStateChanges {
            struct BufferChange {
                BufferHandle    handle;
                CopyBufferState final = CopyBufferState::COMMON;
            };
            struct ImageChange {
                ImageHandle          handle;
                ImageBoundaryState   final;
                ImageContentSnapshot contents;
            };
            std::vector<BufferChange> buffers;
            std::vector<ImageChange>  images;
        };

        struct TrackedBufferEntry {
            TrackedBufferStateSnapshot snapshot;
            uint32_t                   pending   = 0;
            bool                       destroyed = false;
        };

        struct TrackedImageEntry {
            TrackedImageStateSnapshot snapshot;
            uint32_t                  pending          = 0;
            uint32_t                  subresourceCount = 0;
            bool                      destroyed        = false;
        };

        struct MockEncodeJob;
        class MockUploadAllocator;

        enum class SlotPhase : uint8_t { IDLE, RECORDING, SUBMITTED, QUARANTINED };

        struct MockSlot {
            std::unique_ptr<MockUploadAllocator> uploadAllocator;
            std::unique_ptr<FrameUploadArena>    uploadArena;
            uint64_t                             generation      = 0;
            SlotPhase                            phase           = SlotPhase::IDLE;
            SubmissionToken                      token;
            std::weak_ptr<const uint8_t>         borrower;
            const BackendCompiledFrame          *issuedPlan      = nullptr;
            CompiledFrameIdentity                issuedIdentity;
            const RecordedFrame                 *issuedRecording = nullptr;
            std::unique_ptr<RecordedFrame>       retained;
            std::optional<EncodingTicket>        ticket;
            std::shared_ptr<MockEncodeJob>       asyncJob;
            FrameCollectResult                   encoded  = FramePending{};
            bool                                 reported = false;
            std::vector<SurfacePresentItem>      pendingPresents;
        };

        FrameError MakeDeviceLostError() const;
        void       PromoteCompletedReadbacksLocked(uint64_t serial);
        std::optional<FrameError> ValidateSlotLocked(BackendFrameSlot slot, bool allowTerminal = false) const noexcept;
        void       DrainAllAsyncJobs() noexcept;
        void       InitSlotsLocked();

        MockRenderBackendConfig                                                                 config;
        mutable std::mutex                                                                      mutex;
        uint32_t                                                                                deviceEpoch       = 1;
        bool                                                                                    deviceLost        = false;
        std::string                                                                             deviceLostReason;
        uint64_t                                                                                submittedSerial   = 0;
        uint64_t                                                                                completedSerial   = 0;
        uint64_t                                                                                recordingId       = 0;
        uint64_t                                                                                sessionId         = 0;
        uint64_t                                                                                uploadFrameSerial = 0;
        uint32_t                                                                                slotCursor        = 0;
        bool                                                                                    gpuProfiling      = false;
        TransientAliasingMode                                                                   aliasingMode      = TransientAliasingMode::HEAP;
        BackendSlotTable<BufferHandleTag, MockBuffer>                                           buffers;
        BackendSlotTable<ImageHandleTag, MockImage>                                             images;
        BackendSlotTable<SamplerHandleTag, MockSampler>                                         samplers;
        BackendSlotTable<ShaderHandleTag, MockShader>                                           shaders;
        BackendSlotTable<SurfaceHandleTag, MockSurface>                                         surfaces;
        BindlessSlotTable                                                                       bindless;
        std::unordered_map<BufferHandle, TrackedBufferEntry, BackendHandleHash<BufferHandleTag>> trackedBuffers;
        std::unordered_map<ImageHandle, TrackedImageEntry, BackendHandleHash<ImageHandleTag>>    trackedImages;
        uint32_t                                                                                trackedImageSubresources = 0;
        std::vector<MockSlot>                                                                   slots;
        std::vector<MockSubmittedFrame>                                                         submittedFrames;
        std::vector<CompletedReadback>                                                          pendingReadbacks;
        std::vector<CompletedReadback>                                                          readyReadbacks;
        std::function<void()>                                                                   wakeupCallback;
    };

} // namespace sky::aurora
