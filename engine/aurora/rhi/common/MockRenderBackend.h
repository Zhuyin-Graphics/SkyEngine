#pragma once

#include <aurora/backend/IFrameContext.h>
#include <aurora/backend/IRenderBackend.h>
#include <common/BindingGroupCache.h>
#include <common/BindlessSlotTable.h>
#include <common/PagedHandleTable.h>
#include <common/TimelineRegistry.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sky::aurora {

    class FrozenFrameGraph;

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
            caps.supportsDepthStencilResolve   = true;
            caps.supportedDepthResolveModeMask = static_cast<uint8_t>(DepthResolveModeFlagBit::SAMPLE_ZERO) |
                                                 static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM) |
                                                 static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM);
            return caps;
        }();
        uint32_t              inflightFrames                    = 2;
        uint64_t              uploadPageBytes                   = 64ull * 1024;
        uint64_t              maxUploadBytes                    = 16ull * 1024 * 1024;
        uint32_t              trackedResources                  = 2048;
        uint32_t              trackedImageSubresources          = MAX_FRAME_IMAGE_SUBRESOURCES;
        TransientAliasingMode transientAliasingMode             = TransientAliasingMode::HEAP;
        bool                  autoCompleteOnSubmit              = false;
        bool                  autoCompleteUploads               = true;
        uint32_t              maxFrameContexts                  = 4;
        UploadQueuePolicy     uploadQueuePolicy                 = UploadQueuePolicy::AUTO;
        uint64_t              deviceUploadRingBytes             = 16ull * 1024 * 1024;
        uint32_t              persistentBindingGroupDescriptors = 8192;
        uint32_t              persistentSamplerTableDescriptors = 512;
        bool                  forceDisableBindless              = false;
        bool                  forceDisableDepthStencilResolve   = false;
        bool                  forceDisableResidencySet          = false;
    };

    struct MockSubmittedFrame {
        uint64_t   serial        = 0;
        uint64_t   graphId       = 0;
        uint32_t   livePassCount = 0;
        uint32_t   readbackCount = 0;
        TimelineId timeline      = INVALID_TIMELINE_ID;
    };

    struct MockUploadRecord {
        uint64_t   timelineValue      = 0;
        QueueClass preferredQueue     = QueueClass::TRANSFER;
        bool       usedCopyQueue      = false;
        bool       usedQfot           = false;
        bool       usedCrossQueueSync = false;
        uint64_t   payloadBytes       = 0;
        uint64_t   copyBytes          = 0;
        uint32_t   bufferCount        = 0;
        uint32_t   imageCount         = 0;
    };

    struct MockLiveResourceCounts {
        uint32_t buffers  = 0;
        uint32_t images   = 0;
        uint32_t samplers = 0;
        uint32_t shaders  = 0;
        uint32_t surfaces = 0;
        uint32_t bindless = 0;
    };

    struct MockBindingGroupBlock {
        uint32_t offset    = 0;
        uint32_t blockSize = 0;
    };

    // Thread-safe CPU IRenderBackend matching production timelines, upload ring, caches, and IFrameContext.
    class MockRenderBackend final : public IRenderBackend {
    public:
        explicit MockRenderBackend(MockRenderBackendConfig config = {});
        ~MockRenderBackend() override;

        API                        GetAPI() const noexcept override;
        const AdapterInfo         &GetAdapterInfo() const noexcept override;
        const BackendCapabilities &GetCapabilities() const noexcept override;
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

        std::variant<FrameError, std::unique_ptr<IFrameContext>> CreateFrameContext(const FrameContextInit &init = {}) noexcept override;

        std::variant<FrameError, UploadStaging> AcquireUploadStaging(uint64_t size, uint64_t alignment = 256) noexcept override;
        FrameOperationResult                    ReleaseUploadStaging(uint64_t stagingToken) noexcept override;
        std::variant<FrameError, SyncPoint>
        SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue = QueueClass::TRANSFER) noexcept override;
        UploadStatus                        QueryUpload(SyncPoint point) const noexcept override;
        TimelineId                          GetUploadTimelineId() const noexcept override;
        uint64_t                            AddUploadCompletionListener(std::function<void()> callback) override;
        void                                RemoveUploadCompletionListener(uint64_t listenerId) noexcept override;

        RetireSet CaptureRetireSet() const noexcept override;
        bool      IsRetired(const RetireSet &retireSet) const noexcept override;
        bool      IsPointCompleted(SyncPoint point) const noexcept override;
        void      EnqueueRetire(RetireSet retireSet, std::function<void()> releaser) override;
        size_t    ReclaimRetired() noexcept override;

        bool                  SetTransientAliasingMode(TransientAliasingMode mode) noexcept override;
        TransientAliasingMode GetTransientAliasingMode() const noexcept override;
        void                  WaitIdle() noexcept override;

        // Deterministic test control, failure injection, and inspection hooks.
        void                                           SetDeferCompletion(bool defer) noexcept;
        void                                           SetAutoCompleteUploads(bool enabled) noexcept;
        void                                           SetCapabilities(BackendCapabilities caps) noexcept;
        void                                           SetUploadQueuePolicy(UploadQueuePolicy policy) noexcept;
        void                                           CompleteUpTo(uint64_t serial) noexcept;
        void                                           CompleteTimeline(TimelineId timeline, uint64_t value) noexcept;
        void                                           CompleteUploadUpTo(uint64_t value) noexcept;
        void                                           FailUpload(uint64_t value) noexcept;
        void                                           CompleteNext(TimelineId timeline = INVALID_TIMELINE_ID) noexcept;
        void                                           CompleteAll() noexcept;
        void                                           InjectDeviceLost(std::string reason = "Injected mock device loss");
        void                                           InjectNextUploadFailure(FrameError error);
        void                                           InjectNextUploadExecutionFailure();
        void                                           InjectNextFrameSubmitRejected(FrameError error);
        void                                           InjectNextCompileFailure(FrameError error);
        void                                           InjectNextEncodeFailure(FrameError error);
        bool                                           IsDeviceLost() const noexcept;
        uint64_t                                       GetLastSubmittedSerial() const noexcept;
        uint32_t                                       GetActiveFrameContextCount() const noexcept;
        MockLiveResourceCounts                         GetLiveResourceCounts() const noexcept;
        MockLiveResourceCounts                         GetLiveHandleCounts() const noexcept;
        std::vector<MockSubmittedFrame>                GetSubmittedFrames() const;
        std::vector<MockUploadRecord>                  GetUploadRecords() const;
        uint64_t                                       GetTotalUploadPayloadBytes() const noexcept;
        uint64_t                                       GetTotalUploadCopyBytes() const noexcept;
        BindingGroupCache<MockBindingGroupBlock>::Stats GetBindingGroupCacheStats() const noexcept;
        BindingGroupCache<MockBindingGroupBlock, SamplerTableCacheKey, SamplerTableCacheKeyHash>::Stats GetSamplerTableCacheStats() const noexcept;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockBuffer(BufferHandle handle) const noexcept;
        std::variant<FrameError, std::vector<uint8_t>> ReadMockImage(ImageHandle handle) const noexcept;

    private:
        class MockFrameContext;
        friend class MockFrameContext;

        struct MockBuffer {
            BackendBufferDesc                     desc;
            std::shared_ptr<std::vector<uint8_t>> storage;
            bool                                  internalUploadPage = false;
            std::atomic_uint64_t                  bindingVersion{1u};
            mutable std::mutex                    writeMutex;
        };

        struct MockImage {
            BackendImageDesc     desc;
            std::vector<uint8_t> storage;
            bool                 surfaceOwned         = false;
            SurfaceHandle        surfaceHandle;
            uint64_t             surfaceAcquireSerial = 0;
            std::atomic_uint64_t bindingVersion{1u};
            mutable std::mutex   writeMutex;
        };

        struct MockSampler {
            BackendSamplerDesc desc;
        };

        struct MockShader {
            std::shared_ptr<const ShaderReflection>     reflection;
            std::shared_ptr<const ShaderParameterTable> parameters;
            uint64_t                                    fingerprint = 0;
        };

        struct MockSurfaceAcquire {
            uint64_t    acquireSerial = 0;
            ImageHandle imageHandle;
            bool        submitted     = false;
        };

        struct MockSurface {
            mutable std::mutex              mutex;
            BackendSurfaceDesc              desc;
            uint64_t                        revision          = 1;
            uint64_t                        nextAcquireSerial = 1;
            std::vector<MockSurfaceAcquire> activeAcquires;
            std::atomic<TimelineId>         ownerTimeline{INVALID_TIMELINE_ID};
        };

        struct MockUploadStagingEntry {
            std::shared_ptr<std::vector<uint8_t>> storage;
            uint64_t                              offset     = 0;
            uint64_t                              size       = 0;
            uint64_t                              alignment  = 1;
            bool                                  isOverflow = false;
            uint64_t                              ringSpanId = 0;
        };

        struct MockUploadRingSpan {
            uint64_t id            = 0;
            uint64_t startOffset   = 0;
            uint64_t endOffset     = 0;
            uint64_t timelineValue = 0;
            bool     released      = false;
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

        enum class SlotPhase : uint8_t { IDLE = 0, RECORDING, SUBMITTED };

        struct ContextRegistryEntry {
            TimelineId                    timelineId = INVALID_TIMELINE_ID;
            std::function<void(uint64_t)> onCompleteUpTo;
            std::function<uint64_t()>     getLastSubmitted;
            std::function<void()>         onDeviceLost;
        };

        FrameError                MakeDeviceLostError() const;
        void                      ApplyCapabilityOverrides() noexcept;
        void                      ReclaimUploadRingLocked() noexcept;
        std::optional<uint64_t>   TryPlaceUploadRingLocked(uint64_t size, uint64_t alignment) const noexcept;
        uint64_t                  GetMockStorageCapBytes() const noexcept;
        void                      InvokeUploadNotify() noexcept;
        std::optional<FrameError> ClaimSurfaceOwner(MockSurface &surf, TimelineId contextTimeline) const noexcept;
        void                      RegisterContextCallbacks(ContextRegistryEntry entry);
        void                      UnregisterContext(TimelineId timelineId) noexcept;
        bool                      ShouldAutoCompleteUploads() const noexcept;
        bool                      ShouldAutoCompleteFrames() const noexcept;
        void                      RecordSubmittedFrame(MockSubmittedFrame item);
        std::optional<FrameError> TakeInjectedCompileFailure() noexcept;
        std::optional<FrameError> TakeInjectedEncodeFailure() noexcept;
        std::optional<FrameError> TakeInjectedSubmitRejected() noexcept;

        MockRenderBackendConfig config;
        std::atomic_bool        deviceLost{false};
        mutable std::mutex      deviceLostReasonMutex;
        std::string             deviceLostReason;
        std::atomic_bool        autoCompleteFrames{false};
        std::atomic_bool        autoCompleteUploadsFlag{true};
        std::atomic_uint8_t     uploadQueuePolicy{static_cast<uint8_t>(UploadQueuePolicy::AUTO)};
        std::atomic_uint8_t     aliasingMode{static_cast<uint8_t>(TransientAliasingMode::HEAP)};
        std::atomic_uint32_t    activeFrameContexts{0u};
        std::atomic_uint64_t    totalUploadPayloadBytes{0u};
        std::atomic_uint64_t    totalUploadCopyBytes{0u};

        // Lock-free-lookup paged generational handle tables.
        PagedHandleTable<BufferHandleTag, MockBuffer>   buffers;
        PagedHandleTable<ImageHandleTag, MockImage>     images;
        PagedHandleTable<SamplerHandleTag, MockSampler> samplers;
        PagedHandleTable<ShaderHandleTag, MockShader>   shaders;
        PagedHandleTable<SurfaceHandleTag, MockSurface> surfaces;
        BindlessSlotTable                               bindless;

        // Timelines and out-of-lock deferred retirement queue.
        TimelineRegistry timelines;
        RetireQueue      retireQueue;
        TimelineId       uploadTimelineId = INVALID_TIMELINE_ID;

        // Device-scope upload staging ring and upload submission serialization.
        std::mutex                                           uploadSubmitMutex;
        std::mutex                                           uploadStagingMutex;
        std::shared_ptr<std::vector<uint8_t>>                uploadRingStorage;
        uint64_t                                             uploadRingBaseOffset = 0u;
        uint64_t                                             uploadRingCapacity   = 0u;
        uint64_t                                             uploadRingHead       = 0u;
        uint64_t                                             uploadRingTail       = 0u;
        uint64_t                                             nextStagingToken     = 1u;
        uint64_t                                             nextRingSpanId       = 1u;
        std::deque<MockUploadRingSpan>                       uploadRingSpans;
        std::unordered_map<uint64_t, MockUploadStagingEntry> stagingEntries;
        mutable std::mutex                                   uploadStatusMutex;
        std::unordered_set<uint64_t>                         failedUploadValues;
        std::vector<MockUploadRecord>                        uploadRecords;
        mutable std::mutex                                      uploadNotifyMutex;
        uint64_t                                                nextUploadListenerId = 1u;
        std::vector<std::pair<uint64_t, std::function<void()>>> uploadCompletionListeners;

        // Device-scope Region 2 BindingGroupCache and bounded SamplerTableCache.
        std::mutex                                                                               region2AllocMutex;
        PowerOfTwoBlockAllocator                                                                 region2BgAllocator;
        PowerOfTwoBlockAllocator                                                                 region2SamplerAllocator;
        BindingGroupCache<MockBindingGroupBlock>                                                 bindingGroupCache;
        BindingGroupCache<MockBindingGroupBlock, SamplerTableCacheKey, SamplerTableCacheKeyHash> samplerTableCache;

        // Registered MockFrameContexts for test completion control.
        mutable std::mutex                contextsMutex;
        std::vector<ContextRegistryEntry> registeredContexts;

        // Failure injection state.
        std::mutex                injectMutex;
        std::optional<FrameError> injectedUploadFailure;
        bool                      injectedUploadExecutionFailure = false;
        std::optional<FrameError> injectedSubmitRejected;
        std::optional<FrameError> injectedCompileFailure;
        std::optional<FrameError> injectedEncodeFailure;

        // Submitted frame history for test inspection.
        mutable std::mutex              mutex;
        uint64_t                        submittedSerial = 0;
        std::vector<MockSubmittedFrame> submittedFrames;
    };

} // namespace sky::aurora
