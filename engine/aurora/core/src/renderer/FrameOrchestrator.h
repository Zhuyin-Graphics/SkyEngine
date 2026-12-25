#pragma once

#include "BackendHandleOwner.h"
#include "RenderThreadSystem.h"
#include "graph/FrameComposer.h"
#include "graph/FrameFeatureRegistry.h"
#include "graph/FrameGraphBuilder.h"
#include "prepare/PreparedScene.h"
#include "prepare/ScenePrepareScheduler.h"
#include "resource/RenderResourceManager.h"
#include "scene/CpuSceneStore.h"
#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/IRenderer.h>
#include <aurora/renderer/RenderResourceHost.h>
#include <common/SerialRetirementQueue.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sky::aurora {

    enum class OrchestratorState : uint8_t {
        STARTING = 0,
        RUNNING,
        DEVICE_LOST,
        DRAINING,
        STOPPED,
        FAILED,
        END,
    };

    struct FrameOrchestratorInit {
        uint32_t                   inflightFrames           = 2;
        uint32_t                   maxInflightEncodes       = 2;
        uint32_t                   maxPendingPackets        = 2;
        uint32_t                   maxOutstandingPackets    = 0; // 0 disables unpolled-completion backpressure cap.
        uint32_t                   frameWorkers             = 2;
        uint32_t                   backgroundWorkers        = 2;
        uint32_t                   prepareWorkers           = 0;
        uint32_t                   encodeWorkers            = 0;
        uint64_t                   maxPendingResourceBytes  = 64ull * 1024 * 1024;
        bool                       allowHeadlessEmptySubmit = true;
        bool                       autoShutdownOnDeviceLost = false;
        RenderResourceBudgetConfig resourceBudget;
        // Optional deterministic hooks executed inside RenderFramePool tasks for concurrency/overlap tests.
        std::function<void(uint64_t sequence, uint32_t frameSlot)>     onEncodeTask;
        std::function<void(uint64_t sequence, uint32_t prepareParity)> onPrepareTask;
    };

    struct FrameOrchestratorTelemetry {
        uint64_t submittedFrames        = 0;
        uint64_t completedFrames        = 0;
        uint64_t overlappedPrepareCount = 0;
        uint64_t wakeCount              = 0;
        uint64_t retiredCount           = 0;
    };

    // Single unified event-driven 3-thread-domain Reactor over IRenderBackend.
    class FrameOrchestrator final {
    public:
        static std::variant<RendererError, std::unique_ptr<FrameOrchestrator>>
        Create(IRenderBackend &backend, const FrameOrchestratorInit &init = {});

        ~FrameOrchestrator();

        FrameOrchestrator(const FrameOrchestrator &)            = delete;
        FrameOrchestrator &operator=(const FrameOrchestrator &) = delete;

        PacketSubmitResult                  TrySubmit(std::unique_ptr<FramePacket> &packet);
        size_t                              PollEvents(std::span<RendererEvent> destination);
        OrchestratorState                   GetState() const noexcept;
        RendererInfo                        GetInfo() const noexcept;
        std::shared_ptr<RenderResourceHost> GetResourceHost() const noexcept;
        bool                                RequestCancelPrepare();
        void                                RequestShutdown();
        void                                Join();
        bool                                SetGpuProfilingEnabled(bool enabled) noexcept;
        bool                                IsGpuProfilingEnabled() const noexcept;
        bool                                SetTransientAliasingMode(TransientAliasingMode mode) noexcept;
        TransientAliasingMode               GetTransientAliasingMode() const noexcept;
        FrameOrchestratorTelemetry          GetTelemetry() const noexcept;
        RenderThreadSystem                 *GetThreadSystem() noexcept;

    private:
        using Clock = std::chrono::steady_clock;

        struct FrameCpuTelemetry {
            double   applyMs               = 0;
            double   prepareMs             = 0;
            double   buildGraphMs          = 0;
            double   compileMs             = 0;
            double   encodeWaitMs          = 0;
            double   submitMs              = 0;
            uint32_t prepareChunks         = 0;
            bool     prepareSerialFallback = false;
            uint32_t uploadPages           = 0;
            uint32_t uploadCopyPasses      = 0;
            uint64_t uploadBytes           = 0;
        };

        struct QueuedPacket {
            std::unique_ptr<FramePacket> packet;
            std::vector<ResourceOp>      resourceOps;
        };

        struct OutputState {
            CpuViewportState            cpu;
            ImageHandle                 image;
            std::shared_ptr<const void> imageOwner;
            Image::Descriptor           descriptor;
            bool                        initialized = false;
            SurfaceHandle               surface;
            Extent2D                    requestedExtent{};
            bool                        resizePending       = false;
            uint64_t                    lastSubmittedSerial = 0;
        };

        struct SurfaceSnapshot {
            ViewportId       viewport;
            SurfaceHandle    surface;
            uint64_t         revision = 0;
            Extent2D         extent{};
            SurfaceTransform transform       = SurfaceTransform::IDENTITY;
            uint64_t         surfaceRevision = 0;
            PixelFormat      format          = PixelFormat::UNDEFINED;
        };

        struct AcquiredSurface {
            SurfaceSnapshot      snapshot;
            AcquiredSurfaceImage acquired;
        };

        struct PendingReadback {
            uint64_t    requestId = 0;
            ViewportId  viewport;
            Extent2D    extent{};
            PixelFormat format = PixelFormat::RGBA8_UNORM;
        };

        struct PendingRetirement {
            uint64_t                     sequence = 0;
            std::optional<CpuRetirement> id;
            ImageHandle                  image;
            SurfaceHandle                surface;
        };

        struct FeatureOwners {
            std::vector<FrameFeatureUse>   features;
            std::vector<SceneExtensionUse> extensions;
        };

        struct ActivePrepare {
            uint64_t                                          sequence = 0;
            uint32_t                                          parity   = 0;
            double                                            timeSeconds  = 0.0;
            float                                             deltaSeconds = 0.0f;
            std::vector<FrameExtensionPayload>                extensions;
            std::vector<ViewportId>                           readbacks;
            std::vector<SurfaceSnapshot>                      surfaceSnapshots;
            std::map<uint32_t, std::shared_ptr<OutputState>>  outputVersions;
            std::vector<FrameFeatureUse>                      features;
            std::vector<SceneExtensionUse>                    sceneExtensions;
            std::shared_ptr<const FrozenCpuFrame>             frozen;
            PreparedSceneProgram                              program;
            std::shared_ptr<PrepareJobGroup>                  group;
            FrameCpuTelemetry                                 cpuTelemetry;
            Clock::time_point                                 prepareStart;
            std::shared_ptr<std::atomic<bool>>                done = std::make_shared<std::atomic<bool>>(false);
        };

        struct PreparedWork {
            uint64_t                                         sequence     = 0;
            double                                           timeSeconds  = 0.0;
            float                                            deltaSeconds = 0.0f;
            std::shared_ptr<const PreparedFrame>             prepared;
            std::vector<SurfaceSnapshot>                     surfaceSnapshots;
            std::vector<ViewportId>                          readbacks;
            std::map<uint32_t, std::shared_ptr<OutputState>> outputVersions;
            std::vector<FrameFeatureUse>                     features;
            std::vector<SceneExtensionUse>                   sceneExtensions;
            std::shared_ptr<const ISceneGeometryResolver>    sceneGeometry;
            FrameCpuTelemetry                                cpuTelemetry;
        };

        struct EncodingWork {
            uint64_t                                    sequence         = 0;
            bool                                        useRealSubmit    = false;
            uint32_t                                    headlessSlot     = UINT32_MAX;
            BackendFrameSlot                            slot;
            EncodingTicket                              ticket;
            std::shared_ptr<const FrozenFrameGraph>     headlessGraph;
            std::vector<SurfacePresentItem>             presents;
            std::vector<ReadbackRequest>                readbackRequests;
            std::vector<PendingReadback>                readbacks;
            std::vector<PendingImageStatistics>         statistics;
            std::vector<std::shared_ptr<OutputState>>   offscreenOutputs;
            std::vector<FrameFeatureUse>                features;
            std::shared_ptr<const void>                 retainedOwners;
            FrameCpuTelemetry                           cpuTelemetry;
            Clock::time_point                           dispatchTime;
            std::atomic<bool>                           headlessDone{false};
            bool                                        polledPending{false};
            std::optional<FrameError>                   encodeError;
        };

        struct InflightGpuFrame {
            uint64_t                            sequence      = 0;
            uint64_t                            serial        = 0;
            bool                                useRealSubmit = false;
            uint32_t                            headlessSlot  = UINT32_MAX;
            std::vector<PendingReadback>        readbacks;
            std::vector<PendingImageStatistics> statistics;
            FrameCpuTelemetry                   cpuTelemetry;
            std::shared_ptr<const void>         retainedOwners;
            std::vector<SurfaceHandle>          surfaces;
        };

        FrameOrchestrator(IRenderBackend &backend, const FrameOrchestratorInit &init);
        std::optional<RendererError> Start();
        void                         RunLoop();
        void                         SyncRuntimeSwitches();
        std::optional<RendererError> ValidatePacketOnCoordinator(const FramePacket &packet) const;
        void                         ReportSurfaceError(ViewportId viewport, PresentationStatus status, GpuError cause, uint64_t packetSequence = 0u);
        void                         UpdateOutput(const CpuViewportState &viewport, uint64_t packetSequence);
        void                         SnapshotOutputs(uint64_t packetSequence = 0u);
        void                         PumpOutputs(uint64_t packetSequence = 0u);
        bool                         RetireFeatureResources(RenderFeatureId id, uint64_t retireAfterSerial);
        bool                         RetireAllFeatureResources(uint64_t retireAfterSerial);
        bool                         IsSurfaceBusy(SurfaceHandle surface) const noexcept;
        bool                         IsViewportClosing(ViewportId id) const noexcept;
        void                         CompleteViewportClose(ViewportId id);
        bool                         AcknowledgeRetirement(const CpuRetirement &retired);
        bool                         HasOlderInflightFrames(uint64_t sequence) const noexcept;
        void                         ProcessPendingRetirements(uint64_t completedSerial);
        void                         DrainAsyncAndGpuCompletions();
        void                         CompleteGpuFrame(InflightGpuFrame frame, const FrameCompletion *completion);
        void                         FinalizeCompletedPrepare();
        void                         TrySubmitReadyEncodes();
        void                         TryComposeAndDispatchEncode();
        void                         ComposeProductionFrame(PreparedWork work, BackendFrameSlot slot);
        void                         TryApplyAndDispatchPrepare();
        void                         ApplyViewportCommands(const FramePacket &packet, const PacketApplyResult &applied);
        std::shared_ptr<const std::vector<ResolvedResourceBinding>> ResolveSceneResourceBindings(uint64_t sequence);
        void                         DiscardEncodingWork(const EncodingWork &work, const FrameError &error);
        void                         PushEvent(RendererEvent event);
        void                         TransitionDeviceLost(uint64_t sequence, const RendererError &error);
        void                         ShutdownCoordinator();

        IRenderBackend                         &backend;
        FrameOrchestratorInit                   init;
        std::shared_ptr<BackendLifetimeAnchor>  backendAnchor;
        std::shared_ptr<RenderResourceHost>     resourceHost;
        std::unique_ptr<RenderThreadSystem>     threads;
        SerialRetirementQueue                   retirementQueue;
        std::unique_ptr<RenderResourceManager>  resourceManager;
        std::unique_ptr<ScenePrepareScheduler>  prepareScheduler;
        FrameSamplerCache                       samplerCache;
        FeatureResourceTracker                  featureResources;
        FrameFeatureRegistry                    features;
        CpuSceneStore                           sceneStore;

        mutable std::mutex                      queueMutex;
        std::deque<QueuedPacket>                pendingPackets;
        uint64_t                                lastAcceptedSequence = 0;
        bool                                    queueClosed          = false;
        std::atomic<uint32_t>                   outstandingPackets{0};

        std::atomic<OrchestratorState>          state{OrchestratorState::STARTING};
        std::atomic<bool>                       shutdownRequested{false};
        std::thread                             coordinatorThread;
        std::mutex                              startMutex;
        std::condition_variable                 startCv;
        bool                                    started = false;
        std::optional<RendererError>            startError;

        RendererInfo                            baseInfo;
        bool                                    supportsGpuProfiling = false;
        std::atomic<bool>                       desiredGpuProfiling{false};
        std::atomic<bool>                       gpuProfilingActive{false};
        std::atomic<uint8_t>                    desiredAliasingMode{static_cast<uint8_t>(TransientAliasingMode::OBJECT)};
        std::atomic<uint8_t>                    aliasingModeActive{static_cast<uint8_t>(TransientAliasingMode::OBJECT)};

        std::mutex                              prepareCancelMutex;
        CompletionToken                         activePrepareToken;
        bool                                    prepareInFlight      = false;
        bool                                    cancelPendingPrepare = false;

        std::mutex                              eventMutex;
        std::deque<RendererEvent>               eventQueue;

        std::map<uint32_t, std::shared_ptr<OutputState>>        outputs;
        std::map<std::pair<uint32_t, uint32_t>, SurfaceHandle>  closingSurfaces;
        std::set<std::pair<uint32_t, uint32_t>>                 closedSurfaces;
        std::map<uint32_t, bool>                                failedOutputs;
        std::vector<SurfaceSnapshot>                            latestSurfaceSnapshots;
        std::vector<PendingRetirement>                          pendingRetirements;
        std::vector<SceneId>                                    pausedScenes;
        std::unordered_map<uint64_t, CompletedReadback>         bufferedReadbacks;
        using VersionCacheKey = std::tuple<Uuid, uint64_t, uint64_t, uint64_t>;
        std::map<VersionCacheKey, std::shared_ptr<const ResourceVersionData>> versionCache;

        std::unique_ptr<ActivePrepare>                  activePrepare;
        std::deque<PreparedWork>                        readyPrepared;
        std::deque<std::shared_ptr<EncodingWork>>       encodingQueue;
        std::deque<InflightGpuFrame>                    inflightGpu;
        std::vector<bool>                               headlessSlotBusy;
        uint32_t                                        nextPrepareParity   = 0;
        uint64_t                                        lastSubmittedSerial      = 0;
        uint64_t                                        lastFailureEventSequence = 0;
        uint64_t                                        nextReadbackId           = 1;
        bool                                            slotWaitBlocked     = false;
        std::optional<RendererError>                    terminalError;

        std::atomic<uint64_t>                           submittedFrameCount{0};
        std::atomic<uint64_t>                           completedFrameCount{0};
        std::atomic<uint64_t>                           overlappedPrepareCount{0};
        std::atomic<uint64_t>                           retiredCount{0};
    };

} // namespace sky::aurora
