#pragma once

#include "FrameGraphSession.h"
#include "RenderDeviceSession.h"
#include "RenderThreadSystem.h"
#include "frame/CpuRenderCoordinator.h"
#include "prepare/PreparedScene.h"
#include "resource/RenderResourceManager.h"
#include "resource/ResourceUploader.h"
#include "resource/SceneGeometryCache.h"
#include <aurora/backend/IRenderBackend.h>
#include <common/SerialRetirementQueue.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sky::aurora {

    // Live Coordinator runtime owning RenderDeviceSession, FrameGraphSession, resources, and retirement.
    class RuntimeFrameOrchestrator final : public CpuCoordinatorRuntime {
    public:
        RuntimeFrameOrchestrator(RendererInitInfo init, Instance &instance, std::shared_ptr<RuntimeEvents> events);
        ~RuntimeFrameOrchestrator() override = default;

        void                         SetWakeup(std::function<void()> wakeup) override;
        bool                         HasInFlightWork() const override;
        std::optional<RendererError> Initialize() override;
        std::optional<RendererError> Validate(const FramePacket &packet) const override;
        std::optional<RendererError> Applied(CpuSceneStore &store, FramePacket &packet, const PacketApplyResult &applied) override;
        CpuPrepareBuildResult        Build(const FrozenCpuFrame &frame) override;
        bool                         RecoverPrepareFailure(const CpuPacketCompleted &result) override;
        std::optional<RendererError> Prepared(CpuSceneStore &store, const CpuPacketCompleted &result) override;
        std::optional<RendererError> Pump(CpuSceneStore &store) override;
        std::optional<RendererError> Shutdown(CpuSceneStore &store) override;

    private:
        std::optional<RendererError> CacheRaster(const RenderResourcePayload &payload);
        bool                         HasUploads() const;
        void                         PublishResources();
        void                         Acknowledge(CpuSceneStore &store, const CpuRetirement &retired);
        void                         Retire(CpuSceneStore &store);
        void                         Discard(const EncodingFrame &frame, const FrameError &error);
        void                         Abandon(const EncodingFrame &frame);
        void                         RecordTerminal(const FrameError &error);
        void                         ApplyPacketEffects(CpuSceneStore &store, FramePacket &packet, const PacketApplyResult &applied);
        void                         SynchronizeSceneResources(CpuSceneStore &store, uint64_t sequence, std::span<const SceneId> changedScenes);
        void                         SupplyCpuResources(FramePacket &packet);
        void                         FreezePrepareResources(CpuSceneStore &store);
        void                         QueuePreparedFrame(std::shared_ptr<const PreparedFrame> prepared);
        void                         PollSubmissions();
        void                         SubmitEncodedFrames();
        void                         RefreshResources(CpuSceneStore &store);
        std::optional<RendererError> StartPendingFrame();

        RendererInitInfo                                  init;
        std::shared_ptr<RuntimeEvents>                    events;
        std::function<void()>                             wakeCoordinator;
        RenderDeviceSession                               deviceSession;
        std::unique_ptr<ResourceCatalog>                  catalog;
        std::unique_ptr<ResourceUploader>                 uploader;
        std::unique_ptr<FrameGraphSession>                graphSession;
        SerialRetirementQueue                             retirementQueue;
        std::map<ResourceKey, ResourceTicket>             tickets;
        std::map<ResourceKey, RenderResourceState>        resourceStates;
        SceneGeometryCache                                sceneGeometry;
        std::map<ResourceKey, PreparedMeshLayout>         meshes;
        std::map<ResourceKey, PreparedMaterialTechniques> materials;
        FrameFeatureRegistry                              features;
        std::vector<FrameExtensionPayload>                pendingExtensions;
        double                                            pendingTime  = 0;
        float                                             pendingDelta = 0;
        std::optional<PreparedSceneProgram>               scenePreparation;
        std::vector<SceneId>                              pausedScenes;
        FrozenResourceCatalog                             prepareResources;
        std::vector<RenderResourceKey>                    externalDependencies;
        std::vector<ViewportId>                           requestedReadbacks;
        std::deque<PreparedRenderFrame>                   pending;
        std::vector<EncodingFrame>                        encoding;
        std::map<uint64_t, SubmittedFrame>                submissions;
        std::vector<RetirementRecord>                     retirements;
        std::optional<RendererError>                      terminal;
        bool                                              stopping = false;
        FrameCpuTelemetry                                 pendingCpuTelemetry;
        RuntimeClock::time_point                          pendingPrepareStart;
        std::mutex                                        backpressureMutex;
        std::condition_variable                           backpressureCv;
        uint64_t                                          backpressureEpoch = 0;
    };

    enum class OrchestratorState : uint8_t {
        STARTING = 0,
        RUNNING,
        DEVICE_LOST,
        DRAINING,
        STOPPED,
        FAILED,
        END,
    };

    struct BackendOrchestratorInit {
        uint32_t                   inflightFrames       = 2;
        uint32_t                   maxInflightEncodes   = 2;
        uint32_t                   maxPendingPackets    = 2;
        uint32_t                   frameWorkers         = 2;
        uint32_t                   backgroundWorkers    = 2;
        RenderResourceBudgetConfig resourceBudget;
        // Optional deterministic hook executed inside RenderFramePool encode tasks for concurrency tests.
        std::function<void(uint64_t sequence, uint32_t frameSlot)> onEncodeTask;
        // Optional deterministic hook executed inside RenderFramePool prepare tasks for overlap tests.
        std::function<void(uint64_t sequence, uint32_t prepareParity)> onPrepareTask;
    };

    struct BackendOrchestratorTelemetry {
        uint64_t submittedFrames       = 0;
        uint64_t completedFrames       = 0;
        uint64_t overlappedPrepareCount = 0;
        uint64_t wakeCount             = 0;
        uint64_t retiredCount          = 0;
    };

    // Event-driven 3-thread-domain Reactor over IRenderBackend (supports MockRenderBackend headless stress tests).
    class BackendFrameOrchestrator final {
    public:
        static std::variant<RendererError, std::unique_ptr<BackendFrameOrchestrator>>
        Create(IRenderBackend &backend, const BackendOrchestratorInit &init = {});

        ~BackendFrameOrchestrator();

        BackendFrameOrchestrator(const BackendFrameOrchestrator &)            = delete;
        BackendFrameOrchestrator &operator=(const BackendFrameOrchestrator &) = delete;

        PacketSubmitResult           TrySubmit(std::unique_ptr<FramePacket> &packet);
        size_t                       PollEvents(std::span<RendererEvent> destination);
        OrchestratorState            GetState() const noexcept;
        bool                         RequestCancelPrepare();
        void                         RequestShutdown();
        void                         Join();
        BackendOrchestratorTelemetry GetTelemetry() const noexcept;
        RenderThreadSystem          *GetThreadSystem() noexcept;

    private:
        struct OffscreenTarget {
            ViewportId  id;
            Extent2D    extent{};
            PixelFormat format = PixelFormat::RGBA8_UNORM;
            ImageHandle image;
            uint64_t    lastSubmittedSerial = 0;
        };

        struct NativeSurfaceTarget {
            ViewportId    id;
            Extent2D      extent{};
            uint64_t      nativeWindow = 0;
            PixelFormat   format       = PixelFormat::RGBA8_UNORM;
            SurfaceHandle surface;
            uint64_t      lastSubmittedSerial = 0;
        };

        struct ReadbackTargetSnapshot {
            ViewportId  viewport;
            ImageHandle image;
            Extent2D    extent{};
            PixelFormat format = PixelFormat::RGBA8_UNORM;
        };

        struct PendingRetirement {
            uint64_t                     sequence = 0;
            std::optional<CpuRetirement> id;
            ImageHandle                  image;
            SurfaceHandle                surface;
        };

        struct PendingSurfaceResize {
            uint64_t      sequence = 0;
            ViewportId    id;
            SurfaceHandle surface;
            Extent2D      extent{};
        };

        struct ActivePrepare {
            uint64_t                              sequence = 0;
            uint32_t                              parity   = 0;
            std::shared_ptr<const FrozenCpuFrame> frozen;
            PreparedSceneProgram                  program;
            std::shared_ptr<PrepareJobGroup>      group;
            std::vector<ReadbackTargetSnapshot>   readbackTargets;
            std::shared_ptr<std::atomic<bool>>    done = std::make_shared<std::atomic<bool>>(false);
        };

        struct PreparedWork {
            uint64_t                             sequence = 0;
            std::shared_ptr<const PreparedFrame> prepared;
            std::vector<ReadbackTargetSnapshot>  readbackTargets;
        };

        struct EncodingSlotWork {
            uint64_t                                  sequence = 0;
            uint32_t                                  slot     = 0;
            std::shared_ptr<const FrozenFrameGraph>   graph;
            std::vector<ReadbackRequest>              readbackRequests;
            std::map<uint64_t, ViewportId>            readbackViewports;
            std::map<uint64_t, std::pair<Extent2D, PixelFormat>> readbackMeta;
            std::atomic<bool>                         done{false};
            std::optional<FrameError>                 encodeError;
        };

        struct InflightGpuFrame {
            uint64_t                                             sequence = 0;
            uint64_t                                             serial   = 0;
            uint32_t                                             slot     = 0;
            std::map<uint64_t, ViewportId>                       readbackViewports;
            std::map<uint64_t, std::pair<Extent2D, PixelFormat>> readbackMeta;
        };

        BackendFrameOrchestrator(IRenderBackend &backend, const BackendOrchestratorInit &init);
        std::optional<RendererError> Start();
        void                         RunLoop();
        void                         DrainAsyncAndGpuCompletions();
        void                         FinalizeCompletedPrepare();
        void                         TrySubmitReadyEncodes();
        void                         TryComposeAndDispatchEncode();
        void                         TryApplyAndDispatchPrepare();
        void                         ApplyViewportCommands(const FramePacket &packet, const PacketApplyResult &applied);
        bool                         HasOlderInflightFrames(uint64_t sequence) const noexcept;
        void                         ProcessPendingRetirements(uint64_t completedSerial);
        void                         PushEvent(RendererEvent event);
        void                         TransitionDeviceLost(uint64_t sequence, const RendererError &error);
        void                         ShutdownCoordinator();

        IRenderBackend                         &backend;
        BackendOrchestratorInit                 init;
        std::unique_ptr<RenderThreadSystem>     threads;
        SerialRetirementQueue                   retirementQueue;
        std::unique_ptr<RenderResourceManager>  resourceManager;
        std::unique_ptr<ScenePrepareScheduler>  prepareScheduler;
        CpuSceneStore                           sceneStore;
        FramePacketQueue                        packetQueue;

        std::atomic<OrchestratorState>          state{OrchestratorState::STARTING};
        std::atomic<bool>                       shutdownRequested{false};
        std::thread                             coordinatorThread;
        std::mutex                              startMutex;
        std::condition_variable                 startCv;
        bool                                    started = false;
        std::optional<RendererError>            startError;

        std::mutex                              prepareCancelMutex;
        CompletionToken                         activePrepareToken;

        std::mutex                              eventMutex;
        std::deque<RendererEvent>               eventQueue;

        std::map<uint32_t, OffscreenTarget>           offscreenTargets;
        std::map<uint32_t, NativeSurfaceTarget>       nativeSurfaces;
        std::vector<PendingRetirement>                pendingRetirements;
        std::vector<PendingSurfaceResize>             pendingSurfaceResizes;
        std::unordered_map<uint64_t, CompletedReadback> bufferedReadbacks;
        std::unique_ptr<ActivePrepare>                activePrepare;
        std::deque<PreparedWork>                readyPrepared;
        std::deque<std::shared_ptr<EncodingSlotWork>> encodingQueue;
        std::deque<InflightGpuFrame>            inflightGpu;
        std::vector<bool>                       frameSlotBusy;
        uint32_t                                nextPrepareParity = 0;
        uint64_t                                lastSubmittedSerial = 0;
        uint64_t                                nextReadbackId    = 1;
        std::optional<RendererError>            terminalError;

        std::atomic<uint64_t>                   submittedFrameCount{0};
        std::atomic<uint64_t>                   completedFrameCount{0};
        std::atomic<uint64_t>                   overlappedPrepareCount{0};
        std::atomic<uint64_t>                   retiredCount{0};
    };

} // namespace sky::aurora
