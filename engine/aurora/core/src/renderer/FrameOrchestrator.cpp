#include "FrameOrchestrator.h"

#include "frame/ViewportMapping.h"
#include <aurora/renderer/IRenderStageContributor.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace sky::aurora {
    namespace {

        RendererError MapFrameError(const FrameError &error)
        {
            const auto code = IsDeviceLostError(error)                      ? RendererErrorCode::DEVICE_LOST
                              : error.code == FrameErrorCode::OUT_OF_MEMORY ? RendererErrorCode::OUT_OF_MEMORY
                                                                            : RendererErrorCode::INTERNAL_ERROR;
            return {code, (error.message.empty() ? "Renderer frame operation failed" : error.message) + " (frame=" +
                              std::to_string(static_cast<uint32_t>(error.code)) + ", native=" + std::to_string(error.cause.nativeCode) + ")"};
        }

        double ElapsedMs(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) noexcept
        {
            return std::chrono::duration<double, std::milli>(end - start).count();
        }

        class FeaturePrepareContextImpl final : public FrameFeaturePrepareContext {
        public:
            FeaturePrepareContextImpl(IRenderBackend &backend, RendererInfo info, const FrameBuildInputs &inputs, FeatureResourceTracker &tracker)
                : backend(backend), info(info), inputs(inputs), tracker(tracker)
            {
            }

            void SetActiveOwner(RenderFeatureId ownerId) noexcept
            {
                tracker.SetActiveOwner(ownerId);
            }

            RendererInfo GetRendererInfo() const override
            {
                return info;
            }
            BackendCapabilities GetBackendCapabilities() const noexcept override
            {
                return backend.GetCapabilities();
            }
            const FrameBuildInputs &GetInputs() const override
            {
                return inputs;
            }
            std::variant<FrameError, ShaderHandle> CreateShader(const RenderTechniqueData &source) override
            {
                auto created = CreateFrameShader(backend, source);
                if (const auto *handle = std::get_if<ShaderHandle>(&created)) {
                    tracker.TrackShader(*handle);
                }
                return created;
            }
            FrameOperationResult DestroyShader(ShaderHandle handle) override
            {
                if (handle.IsValid()) {
                    tracker.UntrackShader(handle);
                }
                if (!handle.IsValid()) {
                    return backend.DestroyShader(handle);
                }
                const RetireSet retire = backend.CaptureRetireSet();
                if (backend.IsRetired(retire)) {
                    return backend.DestroyShader(handle);
                }
                if (!backend.GetShaderReflection(handle)) {
                    return backend.DestroyShader(handle);
                }
                IRenderBackend *raw = &backend;
                backend.EnqueueRetire(retire, [raw, handle]() { (void)raw->DestroyShader(handle); });
                return FrameOperationComplete{};
            }
            std::shared_ptr<const ShaderReflection> GetShaderReflection(ShaderHandle handle) const noexcept override
            {
                return backend.GetShaderReflection(handle);
            }
            std::shared_ptr<const ShaderParameterTable> GetShaderParameterTable(ShaderHandle handle) const noexcept override
            {
                return backend.GetShaderParameterTable(handle);
            }
            std::variant<FrameError, BufferHandle> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
            {
                if (!desc.size || !desc.usage) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent buffer requires size and usage"};
                }
                BackendBufferDesc bdesc{};
                bdesc.size   = desc.size;
                bdesc.usage  = desc.usage;
                bdesc.memory = desc.memory;
                auto created = backend.CreateBuffer(bdesc);
                if (const auto *handle = std::get_if<BufferHandle>(&created)) {
                    tracker.TrackBuffer(*handle);
                }
                return created;
            }
            FrameOperationResult DestroyPersistentBuffer(BufferHandle handle) override
            {
                if (handle.IsValid()) {
                    tracker.UntrackBuffer(handle);
                }
                if (!handle.IsValid()) {
                    return backend.DestroyBuffer(handle);
                }
                const RetireSet retire = backend.CaptureRetireSet();
                if (backend.IsRetired(retire)) {
                    return backend.DestroyBuffer(handle);
                }
                if (!backend.GetBufferDesc(handle)) {
                    return backend.DestroyBuffer(handle);
                }
                IRenderBackend *raw = &backend;
                backend.EnqueueRetire(retire, [raw, handle]() { (void)raw->DestroyBuffer(handle); });
                return FrameOperationComplete{};
            }

        private:
            IRenderBackend         &backend;
            RendererInfo            info;
            const FrameBuildInputs &inputs;
            FeatureResourceTracker &tracker;
        };

    } // namespace

    FrameOrchestrator::FrameOrchestrator(IRenderBackend &backendIn, const FrameOrchestratorInit &initIn)
        : backend(backendIn)
        , init(initIn)
        , backendAnchor(std::make_shared<BackendLifetimeAnchor>(&backendIn))
        , resourceHost(RenderResourceHost::Create())
        , graphPool(FrozenFrameGraphPool::Create())
    {
        if (init.prepareWorkers == 0u) {
            init.prepareWorkers = init.frameWorkers;
        }
        if (init.encodeWorkers == 0u) {
            init.encodeWorkers = init.frameWorkers;
        }
    }

    std::variant<RendererError, std::unique_ptr<FrameOrchestrator>> FrameOrchestrator::Create(IRenderBackend              &backend,
                                                                                              const FrameOrchestratorInit &init)
    {
        if (init.inflightFrames == 0u || init.maxPendingPackets == 0u || init.frameWorkers == 0u) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "FrameOrchestrator capacities and workers must be nonzero"};
        }
        if (!IsValidScenePipelineProfile(init.pipelineProfile)) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "FrameOrchestrator pipelineProfile is out of range"};
        }
        auto orchestrator = std::unique_ptr<FrameOrchestrator>(new FrameOrchestrator(backend, init));
        if (auto error = orchestrator->Start()) {
            return *error;
        }
        return orchestrator;
    }

    FrameOrchestrator::~FrameOrchestrator()
    {
        RequestShutdown();
        Join();
        ReleaseFrameContext();
    }

    void FrameOrchestrator::ReleaseFrameContext() noexcept
    {
        if (frameContext != nullptr) {
            frameContext->SetCompletionNotify({});
            frameContext = nullptr;
        }
        ownedFrameContext.reset();
    }

    std::optional<RendererError> FrameOrchestrator::Start()
    {
        auto createdThreads = RenderThreadSystem::Create({.frameWorkers = init.frameWorkers});
        if (const auto *error = std::get_if<RendererError>(&createdThreads)) {
            return *error;
        }
        threads = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(createdThreads));

        ScenePrepareInit prepInit;
        prepInit.workers            = std::max<uint32_t>(1u, init.prepareWorkers);
        prepInit.maxParallelNodes   = std::max<uint32_t>(256u, prepInit.workers * 256u);
        prepInit.maxOutputRecords   = 262144;
        prepInit.maxOutputBytes     = 64ull * 1024 * 1024;
        prepInit.externalPool       = &threads->FramePool();
        prepInit.acquireWorkerArena = [](ThreadContext &ctx, uint32_t parity) -> FrameGraphArena * {
            return &static_cast<FrameWorkerContext &>(ctx).PrepareArena(parity);
        };
        auto prepCreated = ScenePrepareScheduler::Create(prepInit);
        if (!prepCreated.scheduler) {
            return prepCreated.error.value_or(RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to initialize prepare scheduler"});
        }
        prepareScheduler = std::move(prepCreated.scheduler);

        if (init.externalFrameContext != nullptr) {
            frameContext = init.externalFrameContext;
        } else {
            FrameContextInit fcInit{};
            fcInit.inflightFrames = init.inflightFrames;
            auto fcCreated        = backend.CreateFrameContext(fcInit);
            if (const auto *err = std::get_if<FrameError>(&fcCreated)) {
                return MapFrameError(*err);
            }
            ownedFrameContext = std::move(std::get<std::unique_ptr<IFrameContext>>(fcCreated));
            frameContext      = ownedFrameContext.get();
        }
        if (!frameContext) {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Backend returned null IFrameContext"};
        }

        const auto activeAliasing = backend.GetTransientAliasingMode();
        const bool activeProfile  = frameContext->IsGpuProfilingEnabled();
        bool       canProfile     = activeProfile;
        if (!activeProfile) {
            if (frameContext->SetGpuProfilingEnabled(true)) {
                canProfile = frameContext->IsGpuProfilingEnabled();
                (void)frameContext->SetGpuProfilingEnabled(false);
            }
        }
        baseInfo             = RendererInfo{backend.GetAPI(),   init.inflightFrames, init.prepareWorkers,
                                init.encodeWorkers, activeAliasing,      ResolveScenePipelineProfile(init.pipelineProfile)};
        supportsGpuProfiling = canProfile;
        desiredGpuProfiling.store(activeProfile, std::memory_order_release);
        gpuProfilingActive.store(activeProfile, std::memory_order_release);
        desiredAliasingMode.store(static_cast<uint8_t>(activeAliasing), std::memory_order_release);
        aliasingModeActive.store(static_cast<uint8_t>(activeAliasing), std::memory_order_release);

        coordinatorThread = std::thread([this]() { RunLoop(); });
        {
            std::unique_lock lock(startMutex);
            startCv.wait(lock, [this] { return started; });
        }
        if (startError) {
            Join();
            ReleaseFrameContext();
            return startError;
        }
        return {};
    }

    PacketSubmitResult FrameOrchestrator::TrySubmit(std::unique_ptr<FramePacket> &packet)
    {
        const auto cur = state.load(std::memory_order_acquire);
        if (cur != OrchestratorState::RUNNING) {
            return {PacketSubmitStatus::REJECTED, {RendererErrorCode::NOT_READY, "FrameOrchestrator is not running"}};
        }
        if (!packet) {
            return {PacketSubmitStatus::REJECTED, {RendererErrorCode::INVALID_PACKET, "FramePacket is null"}};
        }
        if (packet->sequence == 0u || !std::isfinite(packet->timeSeconds) || !std::isfinite(packet->deltaSeconds) || packet->deltaSeconds < 0.f) {
            return {PacketSubmitStatus::REJECTED, {RendererErrorCode::INVALID_PACKET, "FramePacket has invalid sequence or timing"}};
        }

        {
            std::lock_guard lock(queueMutex);
            if (queueClosed) {
                return {PacketSubmitStatus::REJECTED, {RendererErrorCode::NOT_READY, "FrameOrchestrator is shutting down"}};
            }
            if (packet->sequence <= lastAcceptedSequence) {
                return {PacketSubmitStatus::REJECTED, {RendererErrorCode::INVALID_PACKET, "FramePacket sequence must strictly increase"}};
            }
            if (pendingPackets.size() >= init.maxPendingPackets ||
                (init.maxOutstandingPackets != 0u && outstandingPackets.load(std::memory_order_acquire) >= init.maxOutstandingPackets)) {
                // Preserve caller's packet AND RenderResourceHost pending ops intact on BUSY.
                return {PacketSubmitStatus::BUSY, {}};
            }
            lastAcceptedSequence = packet->sequence;
            outstandingPackets.fetch_add(1u, std::memory_order_acq_rel);
            auto drainedOps = resourceHost ? resourceHost->DrainPendingOps() : std::vector<ResourceOp>{};
            pendingPackets.push_back(QueuedPacket{std::move(packet), std::move(drainedOps)});
        }
        threads->Wakeup().Wake(CoordinatorWakeBit::PACKET_ARRIVED);
        return {PacketSubmitStatus::ACCEPTED, {}};
    }

    size_t FrameOrchestrator::PollEvents(std::span<RendererEvent> destination)
    {
        if (destination.empty()) {
            return 0u;
        }
        std::lock_guard lock(eventMutex);
        size_t          count = 0;
        while (count < destination.size() && !eventQueue.empty()) {
            auto &front = eventQueue.front();
            if (std::holds_alternative<FrameCompleted>(front)) {
                uint32_t cur = outstandingPackets.load(std::memory_order_acquire);
                while (cur > 0u && !outstandingPackets.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel)) {
                }
            } else if (const auto *fail = std::get_if<RendererFailure>(&front); fail && fail->packetSequence != 0u) {
                uint32_t cur = outstandingPackets.load(std::memory_order_acquire);
                while (cur > 0u && !outstandingPackets.compare_exchange_weak(cur, cur - 1u, std::memory_order_acq_rel)) {
                }
            }
            destination[count++] = std::move(front);
            eventQueue.pop_front();
        }
        return count;
    }

    OrchestratorState FrameOrchestrator::GetState() const noexcept
    {
        return state.load(std::memory_order_acquire);
    }

    RendererInfo FrameOrchestrator::GetInfo() const noexcept
    {
        RendererInfo info          = baseInfo;
        info.transientAliasingMode = static_cast<TransientAliasingMode>(aliasingModeActive.load(std::memory_order_acquire));
        return info;
    }

    std::shared_ptr<RenderResourceHost> FrameOrchestrator::GetResourceHost() const noexcept
    {
        return resourceHost;
    }

    void FrameOrchestrator::RequestShutdown()
    {
        shutdownRequested.store(true, std::memory_order_release);
        {
            std::lock_guard lock(queueMutex);
            queueClosed = true;
        }
        bool emitStopped = false;
        {
            std::lock_guard lock(shutdownStateMutex);
            if (coordinatorCleanedUp && state.load(std::memory_order_acquire) == OrchestratorState::FAILED) {
                state.store(OrchestratorState::STOPPED, std::memory_order_release);
                emitStopped = true;
            }
        }
        if (emitStopped) {
            PushEvent(RendererStopped{});
        } else if (threads) {
            threads->Wakeup().Wake(CoordinatorWakeBit::SHUTDOWN);
        }
    }

    void FrameOrchestrator::Join()
    {
        if (coordinatorThread.joinable()) {
            coordinatorThread.join();
        }
    }

    bool FrameOrchestrator::SetGpuProfilingEnabled(bool enabled) noexcept
    {
        if (enabled && !supportsGpuProfiling) {
            return false;
        }
        desiredGpuProfiling.store(enabled, std::memory_order_release);
        if (threads) {
            threads->Wakeup().Wake(CoordinatorWakeBit::CONTROL_CHANGED);
        }
        return true;
    }

    bool FrameOrchestrator::IsGpuProfilingEnabled() const noexcept
    {
        return desiredGpuProfiling.load(std::memory_order_acquire);
    }

    bool FrameOrchestrator::SetTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        if (!IsValidTransientAliasingMode(mode)) {
            return false;
        }
        desiredAliasingMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
        if (threads) {
            threads->Wakeup().Wake(CoordinatorWakeBit::CONTROL_CHANGED);
        }
        return true;
    }

    TransientAliasingMode FrameOrchestrator::GetTransientAliasingMode() const noexcept
    {
        return static_cast<TransientAliasingMode>(desiredAliasingMode.load(std::memory_order_acquire));
    }

    FrameOrchestratorTelemetry FrameOrchestrator::GetTelemetry() const noexcept
    {
        return FrameOrchestratorTelemetry{
            submittedFrameCount.load(std::memory_order_acquire),    completedFrameCount.load(std::memory_order_acquire),
            overlappedPrepareCount.load(std::memory_order_acquire), threads ? threads->Wakeup().WakeCount() : 0u,
            retiredCount.load(std::memory_order_acquire),
        };
    }

    RenderThreadSystem *FrameOrchestrator::GetThreadSystem() noexcept
    {
        return threads.get();
    }

    void FrameOrchestrator::SyncRuntimeSwitches()
    {
        const bool wantProfile = desiredGpuProfiling.load(std::memory_order_acquire);
        if (frameContext && wantProfile != frameContext->IsGpuProfilingEnabled()) {
            (void)frameContext->SetGpuProfilingEnabled(wantProfile);
            gpuProfilingActive.store(frameContext->IsGpuProfilingEnabled(), std::memory_order_release);
        }
        const auto wantAliasing = static_cast<TransientAliasingMode>(desiredAliasingMode.load(std::memory_order_acquire));
        if (wantAliasing != backend.GetTransientAliasingMode()) {
            (void)backend.SetTransientAliasingMode(wantAliasing);
            aliasingModeActive.store(static_cast<uint8_t>(backend.GetTransientAliasingMode()), std::memory_order_release);
        }
    }

    std::optional<RendererError> FrameOrchestrator::ValidatePacketOnCoordinator(const FramePacket &packet) const
    {
        if (auto error = features.Validate(packet)) {
            return error;
        }
        const auto validKey = [](const RenderResourceKey &key) { return key.product && key.revision != 0u; };
        for (const auto &payload : packet.extensions) {
            if (!std::all_of(payload.resources.begin(), payload.resources.end(), validKey)) {
                return RendererError{RendererErrorCode::INVALID_PACKET, "Invalid feature resource versions"};
            }
        }
        if (packet.commands.size() > 65536 || packet.readbacks.size() > 16) {
            return RendererError{RendererErrorCode::INVALID_PACKET, "Packet command budget exceeded"};
        }
        return {};
    }

    void FrameOrchestrator::PushEvent(RendererEvent event)
    {
        std::lock_guard lock(eventMutex);
        if (const auto *resource = std::get_if<ResourceStateChanged>(&event)) {
            for (auto &pending : eventQueue) {
                if (auto *old = std::get_if<ResourceStateChanged>(&pending); old && old->resource == resource->resource) {
                    pending = std::move(event);
                    return;
                }
            }
        }
        eventQueue.push_back(std::move(event));
    }

    void FrameOrchestrator::EmitFailureOnce(uint64_t sequence, const RendererError &error)
    {
        if (sequence != 0u && !failedSequences.insert(sequence).second) {
            return;
        }
        PushEvent(RendererFailure{sequence, error});
    }

    void FrameOrchestrator::FailFatal(uint64_t sequence, const RendererError &error)
    {
        if (!terminalError) {
            terminalError = error;
        }
        if (resourceHost) {
            resourceHost->Close();
        }
        {
            std::lock_guard lock(queueMutex);
            queueClosed = true;
        }
        state.store(OrchestratorState::FAILED, std::memory_order_release);
        EmitFailureOnce(sequence, error);
    }

    void FrameOrchestrator::ReportSurfaceError(ViewportId viewport, PresentationStatus status, GpuError cause, uint64_t packetSequence)
    {
        if (status != PresentationStatus::FAILED && status != PresentationStatus::SURFACE_LOST && cause.code != GpuErrorCode::DEVICE_LOST) {
            return;
        }
        const auto    code    = cause.code == GpuErrorCode::DEVICE_LOST   ? RendererErrorCode::DEVICE_LOST
                                : cause.code == GpuErrorCode::UNSUPPORTED ? RendererErrorCode::UNSUPPORTED
                                                                          : RendererErrorCode::NOT_READY;
        const bool    replace = (status == PresentationStatus::SURFACE_LOST);
        const char   *message = code == RendererErrorCode::UNSUPPORTED ? "Viewport presentation is unsupported" : "Viewport is unavailable";
        RendererError error{code, std::string(message) + " (native=" + std::to_string(cause.nativeCode) + ")"};
        const auto    reported = failedOutputs.find(viewport.index);
        if (reported == failedOutputs.end() || reported->second != replace) {
            PushEvent(ViewportFailed{viewport, error, replace});
            failedOutputs[viewport.index] = replace;
        }
        if (error.code == RendererErrorCode::DEVICE_LOST) {
            FailFatal(packetSequence, error);
        } else if (error.code == RendererErrorCode::UNSUPPORTED && !terminalError) {
            terminalError = error;
        }
    }

    void FrameOrchestrator::UpdateOutput(const CpuViewportState &viewport, uint64_t packetSequence)
    {
        if (terminalError || state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            return;
        }
        const auto existing = outputs.find(viewport.id.index);
        if (existing != outputs.end() && existing->second->cpu.id == viewport.id) {
            if (existing->second->cpu.revision != viewport.revision) {
                if (viewport.desc.kind == ViewportKind::NATIVE_WINDOW) {
                    const SurfaceHandle existingSurface = existing->second->surface;
                    auto                next            = std::make_shared<OutputState>();
                    next->cpu                           = viewport;
                    next->surface                       = existingSurface;
                    next->requestedExtent               = viewport.desc.extent;
                    next->resizePending                 = existingSurface.IsValid();
                    if (!existingSurface.IsValid() && viewport.desc.extent.width > 0 && viewport.desc.extent.height > 0) {
                        BackendSurfaceDesc sdesc{};
                        sdesc.windowHandle    = reinterpret_cast<void *>(viewport.desc.nativeWindow);
                        sdesc.width           = viewport.desc.extent.width;
                        sdesc.height          = viewport.desc.extent.height;
                        sdesc.preferredFormat = viewport.desc.format;
                        auto created          = backend.CreateSurface(sdesc);
                        if (const auto *h = std::get_if<SurfaceHandle>(&created)) {
                            next->surface = *h;
                        } else if (const auto *err = std::get_if<FrameError>(&created)) {
                            if (IsDeviceLostError(*err)) {
                                FailFatal(packetSequence, MapFrameError(*err));
                            } else {
                                ReportSurfaceError(viewport.id, PresentationStatus::FAILED,
                                                   err->cause.code != GpuErrorCode::NONE ? err->cause : GpuError{GpuErrorCode::OUT_OF_MEMORY});
                            }
                        }
                    }
                    existing->second = std::move(next);
                } else {
                    if (existing->second->image.IsValid()) {
                        PendingRetirement item;
                        item.sequence = packetSequence;
                        item.image    = existing->second->image;
                        pendingRetirements.push_back(std::move(item));
                    }
                    auto next = std::make_shared<OutputState>();
                    next->cpu = viewport;
                    if (viewport.desc.extent.width > 0 && viewport.desc.extent.height > 0) {
                        next->descriptor.imageType = ImageType::IMAGE_2D;
                        next->descriptor.format    = viewport.desc.format;
                        next->descriptor.extent    = {viewport.desc.extent.width, viewport.desc.extent.height, 1u};
                        next->descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
                        BackendImageDesc bdesc{};
                        bdesc.imageType = next->descriptor.imageType;
                        bdesc.format    = next->descriptor.format;
                        bdesc.extent    = next->descriptor.extent;
                        bdesc.usage     = next->descriptor.usage;
                        auto created    = backend.CreateImage(bdesc);
                        if (const auto *h = std::get_if<ImageHandle>(&created)) {
                            next->image = *h;
                        } else if (const auto *err = std::get_if<FrameError>(&created); err && IsDeviceLostError(*err)) {
                            FailFatal(packetSequence, MapFrameError(*err));
                        }
                    }
                    existing->second = std::move(next);
                }
            }
            return;
        }

        auto output = std::make_shared<OutputState>();
        output->cpu = viewport;
        if (viewport.desc.kind == ViewportKind::NATIVE_WINDOW) {
            if (viewport.desc.extent.width > 0 && viewport.desc.extent.height > 0) {
                BackendSurfaceDesc sdesc{};
                sdesc.windowHandle    = reinterpret_cast<void *>(viewport.desc.nativeWindow);
                sdesc.width           = viewport.desc.extent.width;
                sdesc.height          = viewport.desc.extent.height;
                sdesc.preferredFormat = viewport.desc.format;
                auto created          = backend.CreateSurface(sdesc);
                if (const auto *err = std::get_if<FrameError>(&created)) {
                    if (IsDeviceLostError(*err)) {
                        FailFatal(packetSequence, MapFrameError(*err));
                    } else {
                        ReportSurfaceError(viewport.id, PresentationStatus::FAILED,
                                           err->cause.code != GpuErrorCode::NONE ? err->cause : GpuError{GpuErrorCode::OUT_OF_MEMORY});
                    }
                    return;
                }
                output->surface = std::get<SurfaceHandle>(created);
            }
        } else if (viewport.desc.extent.width > 0 && viewport.desc.extent.height > 0) {
            output->descriptor.imageType = ImageType::IMAGE_2D;
            output->descriptor.format    = viewport.desc.format;
            output->descriptor.extent    = {viewport.desc.extent.width, viewport.desc.extent.height, 1u};
            output->descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
            BackendImageDesc bdesc{};
            bdesc.imageType = output->descriptor.imageType;
            bdesc.format    = output->descriptor.format;
            bdesc.extent    = output->descriptor.extent;
            bdesc.usage     = output->descriptor.usage;
            auto created    = backend.CreateImage(bdesc);
            if (const auto *h = std::get_if<ImageHandle>(&created)) {
                output->image = *h;
            } else if (const auto *err = std::get_if<FrameError>(&created); err && IsDeviceLostError(*err)) {
                FailFatal(packetSequence, MapFrameError(*err));
            }
        }
        outputs[viewport.id.index] = std::move(output);
    }

    bool FrameOrchestrator::IsSurfaceBusy(SurfaceHandle surface) const noexcept
    {
        if (!surface.IsValid()) {
            return false;
        }
        if (activePrepare) {
            for (const auto &snap : activePrepare->surfaceSnapshots) {
                if (snap.surface == surface) {
                    return true;
                }
            }
        }
        for (const auto &prep : readyPrepared) {
            for (const auto &snap : prep.surfaceSnapshots) {
                if (snap.surface == surface) {
                    return true;
                }
            }
        }
        if (activeEncode) {
            for (const auto &present : activeEncode->presents) {
                if (present.surface == surface) {
                    return true;
                }
            }
        }
        for (const auto &gpu : inflightGpu) {
            if (std::find(gpu.surfaces.begin(), gpu.surfaces.end(), surface) != gpu.surfaces.end()) {
                return true;
            }
        }
        return false;
    }

    void FrameOrchestrator::PumpOutputs(uint64_t packetSequence)
    {
        for (auto &[index, output] : outputs) {
            if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
                return;
            }
            if (output->cpu.desc.kind != ViewportKind::NATIVE_WINDOW || !output->surface.IsValid() || !output->resizePending) {
                continue;
            }
            if (IsSurfaceBusy(output->surface)) {
                continue;
            }
            const auto ext = output->requestedExtent;
            if (!ext.width || !ext.height) {
                output->resizePending = false;
                continue;
            }
            const auto res = backend.ResizeSurface(output->surface, ext.width, ext.height);
            if (std::holds_alternative<FrameOperationComplete>(res)) {
                output->resizePending = false;
            } else {
                const auto &err = std::get<FrameError>(res);
                if (IsDeviceLostError(err)) {
                    FailFatal(packetSequence, MapFrameError(err));
                    return;
                }
                if (err.code != FrameErrorCode::INVALID_STATE || err.cause.code != GpuErrorCode::NONE) {
                    output->resizePending = false;
                    ReportSurfaceError(output->cpu.id, PresentationStatus::FAILED, err.cause, packetSequence);
                }
            }
        }
        for (auto it = closingSurfaces.begin(); it != closingSurfaces.end();) {
            if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
                return;
            }
            if (IsSurfaceBusy(it->second)) {
                ++it;
                continue;
            }
            const auto res = backend.DestroySurface(it->second);
            if (std::holds_alternative<FrameOperationComplete>(res)) {
                closedSurfaces.insert(it->first);
                it = closingSurfaces.erase(it);
                retiredCount.fetch_add(1u, std::memory_order_release);
            } else {
                const auto &err = std::get<FrameError>(res);
                if (err.code == FrameErrorCode::INVALID_STATE && err.cause.code == GpuErrorCode::NONE) {
                    ++it;
                } else {
                    if (IsDeviceLostError(err)) {
                        FailFatal(packetSequence, MapFrameError(err));
                    }
                    closedSurfaces.insert(it->first);
                    it = closingSurfaces.erase(it);
                }
            }
        }
    }

    void FrameOrchestrator::SnapshotOutputs(uint64_t packetSequence)
    {
        latestSurfaceSnapshots.clear();
        for (const auto view : sceneStore.SelectPrepareInputs().views) {
            if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
                return;
            }
            const auto *v = sceneStore.FindView(view);
            if (!v) {
                continue;
            }
            if (const auto *viewport = sceneStore.FindViewport(v->desc.output); viewport && !outputs.contains(viewport->id.index)) {
                UpdateOutput(*viewport, packetSequence);
            }
        }
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            return;
        }
        PumpOutputs(packetSequence);
        for (const auto &[index, output] : outputs) {
            if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
                return;
            }
            if (output->cpu.desc.kind != ViewportKind::NATIVE_WINDOW || !output->surface.IsValid()) {
                continue;
            }
            if (!output->cpu.desc.extent.width || !output->cpu.desc.extent.height) {
                sceneStore.SetViewportSurface(output->cpu.id, {});
                continue;
            }
            auto queried = backend.QuerySurface(output->surface);
            if (queried.status == PresentationStatus::OUT_OF_DATE) {
                output->requestedExtent = queried.configuration.extent.width && queried.configuration.extent.height ? queried.configuration.extent
                                                                                                                    : output->cpu.desc.extent;
                output->resizePending   = true;
                if (!IsSurfaceBusy(output->surface) && output->requestedExtent.width && output->requestedExtent.height) {
                    const auto res = backend.ResizeSurface(output->surface, output->requestedExtent.width, output->requestedExtent.height);
                    if (std::holds_alternative<FrameOperationComplete>(res)) {
                        output->resizePending = false;
                        queried               = backend.QuerySurface(output->surface);
                    } else {
                        const auto &err = std::get<FrameError>(res);
                        if (IsDeviceLostError(err)) {
                            FailFatal(packetSequence, MapFrameError(err));
                            return;
                        }
                        if (err.code != FrameErrorCode::INVALID_STATE || err.cause.code != GpuErrorCode::NONE) {
                            output->resizePending = false;
                            ReportSurfaceError(output->cpu.id, PresentationStatus::FAILED, err.cause, packetSequence);
                        }
                    }
                }
            }
            if (queried.status == PresentationStatus::READY) {
                failedOutputs.erase(output->cpu.id.index);
                SurfaceSnapshot snap{};
                snap.viewport        = output->cpu.id;
                snap.surface         = output->surface;
                snap.revision        = output->cpu.revision;
                snap.extent          = queried.configuration.extent;
                snap.transform       = queried.configuration.transform;
                snap.surfaceRevision = queried.configuration.revision;
                snap.format          = queried.configuration.format;
                latestSurfaceSnapshots.push_back(snap);
                sceneStore.SetViewportSurface(output->cpu.id, {ViewportMapping{snap.extent, snap.transform}.LogicalExtent(), snap.format,
                                                               snap.transform, snap.surfaceRevision});
            } else if (queried.status == PresentationStatus::OUT_OF_DATE) {
                sceneStore.SetViewportSurface(output->cpu.id, {});
            } else {
                sceneStore.SetViewportSurface(output->cpu.id, {});
                ReportSurfaceError(output->cpu.id, queried.status, queried.error, packetSequence);
            }
        }
    }

    bool FrameOrchestrator::RetireFeatureResources(RenderFeatureId id)
    {
        std::vector<ShaderHandle> shaders;
        std::vector<BufferHandle> buffers;
        featureResources.TakeOwnerResources(id, shaders, buffers);
        if (shaders.empty() && buffers.empty()) {
            return false;
        }
        const RetireSet retire    = backend.CaptureRetireSet();
        const bool      immediate = backend.IsRetired(retire);
        IRenderBackend *raw       = &backend;
        for (const auto sh : shaders) {
            if (immediate) {
                (void)backend.DestroyShader(sh);
                retiredCount.fetch_add(1u, std::memory_order_release);
            } else {
                backend.EnqueueRetire(retire, [raw, sh]() { (void)raw->DestroyShader(sh); });
            }
        }
        for (const auto buf : buffers) {
            if (immediate) {
                if (frameContext != nullptr) {
                    (void)frameContext->UntrackBuffer(buf);
                }
                (void)backend.DestroyBuffer(buf);
                retiredCount.fetch_add(1u, std::memory_order_release);
            } else {
                backend.EnqueueRetire(retire, [raw, buf]() { (void)raw->DestroyBuffer(buf); });
            }
        }
        return true;
    }

    bool FrameOrchestrator::RetireAllFeatureResources(bool backendIsIdle)
    {
        std::vector<ShaderHandle> shaders;
        std::vector<BufferHandle> buffers;
        featureResources.TakeAllResources(shaders, buffers);
        if (shaders.empty() && buffers.empty()) {
            return false;
        }
        const RetireSet retire    = backendIsIdle ? RetireSet{} : backend.CaptureRetireSet();
        const bool      immediate = backendIsIdle || backend.IsRetired(retire);
        IRenderBackend *raw       = &backend;
        for (const auto sh : shaders) {
            if (immediate) {
                (void)backend.DestroyShader(sh);
            } else {
                backend.EnqueueRetire(retire, [raw, sh]() { (void)raw->DestroyShader(sh); });
            }
        }
        for (const auto buf : buffers) {
            if (immediate) {
                if (frameContext != nullptr) {
                    (void)frameContext->UntrackBuffer(buf);
                }
                (void)backend.DestroyBuffer(buf);
            } else {
                backend.EnqueueRetire(retire, [raw, buf]() { (void)raw->DestroyBuffer(buf); });
            }
        }
        if (immediate) {
            retiredCount.fetch_add(shaders.size() + buffers.size(), std::memory_order_relaxed);
        }
        return true;
    }

    bool FrameOrchestrator::IsViewportClosing(ViewportId id) const noexcept
    {
        const auto key = std::pair{id.index, id.generation};
        return closingSurfaces.contains(key) && !closedSurfaces.contains(key);
    }

    void FrameOrchestrator::CompleteViewportClose(ViewportId id)
    {
        const auto key = std::pair{id.index, id.generation};
        closingSurfaces.erase(key);
        closedSurfaces.erase(key);
    }

    bool FrameOrchestrator::AcknowledgeRetirement(const CpuRetirement &retired)
    {
        if (!sceneStore.AcknowledgeRetirement(retired)) {
            return false;
        }
        std::visit(
            [&](auto id) {
                using T = decltype(id);
                if constexpr (std::is_same_v<T, SceneId>) {
                    for (const auto &feature : features.Snapshot(true)) {
                        feature.lease->registration.feature->OnSceneDestroyed(id);
                    }
                    for (const auto &ext : features.SnapshotExtensions(true)) {
                        ext.lease->registration.extension->OnSceneDestroyed(id);
                    }
                    PushEvent(SceneDestroyed{id});
                } else if constexpr (std::is_same_v<T, RenderEntityRef>) {
                    PushEvent(EntityDestroyed{id});
                } else if constexpr (std::is_same_v<T, ViewId>) {
                    for (const auto &feature : features.Snapshot(true)) {
                        feature.lease->registration.feature->OnViewDestroyed(id);
                    }
                    for (const auto &ext : features.SnapshotExtensions(true)) {
                        ext.lease->registration.extension->OnViewDestroyed(id);
                    }
                    PushEvent(ViewDestroyed{id});
                } else {
                    PushEvent(ViewportDestroyed{id});
                }
            },
            retired);
        return true;
    }

    bool FrameOrchestrator::HasOlderInflightFrames(uint64_t sequence) const noexcept
    {
        const auto older = [sequence](uint64_t seq) { return seq != 0u && seq < sequence; };
        if (activePrepare && older(activePrepare->sequence)) {
            return true;
        }
        for (const auto &prep : readyPrepared) {
            if (older(prep.sequence)) {
                return true;
            }
        }
        if (activeEncode && older(activeEncode->sequence)) {
            return true;
        }
        for (const auto &gpu : inflightGpu) {
            if (older(gpu.sequence)) {
                return true;
            }
        }
        return false;
    }

    void FrameOrchestrator::ProcessPendingRetirements()
    {
        PumpOutputs();
        for (auto it = pendingRetirements.begin(); it != pendingRetirements.end();) {
            if (HasOlderInflightFrames(it->sequence)) {
                ++it;
                continue;
            }
            if (const auto *vpId = it->id ? std::get_if<ViewportId>(&*it->id) : nullptr) {
                if (IsViewportClosing(*vpId)) {
                    ++it;
                    continue;
                }
            }
            if (it->id) {
                // CpuSceneStore cannot acknowledge retirements while frozen by an active Prepare.
                if (activePrepare || !AcknowledgeRetirement(*it->id)) {
                    ++it;
                    continue;
                }
            }
            if (const auto *vpId = it->id ? std::get_if<ViewportId>(&*it->id) : nullptr) {
                CompleteViewportClose(*vpId);
            }
            IRenderBackend *raw = &backend;
            if (it->image.IsValid()) {
                const ImageHandle img    = it->image;
                const RetireSet   retire = backend.CaptureRetireSet();
                if (backend.IsRetired(retire)) {
                    (void)backend.DestroyImage(img);
                    retiredCount.fetch_add(1u, std::memory_order_release);
                } else {
                    backend.EnqueueRetire(retire, [raw, img]() { (void)raw->DestroyImage(img); });
                }
            }
            if (it->surface.IsValid()) {
                const SurfaceHandle surf   = it->surface;
                const RetireSet     retire = backend.CaptureRetireSet();
                if (backend.IsRetired(retire)) {
                    (void)backend.DestroySurface(surf);
                    retiredCount.fetch_add(1u, std::memory_order_release);
                } else {
                    backend.EnqueueRetire(retire, [raw, surf]() { (void)raw->DestroySurface(surf); });
                }
            }
            it = pendingRetirements.erase(it);
        }
        for (const auto retiredId : features.CollectRetired()) {
            (void)RetireFeatureResources(retiredId);
            PushEvent(RenderFeatureRetired{retiredId});
        }
        const size_t reclaimed = backend.ReclaimRetired();
        if (reclaimed > 0u) {
            retiredCount.fetch_add(reclaimed, std::memory_order_release);
        }
    }

    void FrameOrchestrator::ApplyViewportCommands(const FramePacket &packet, const PacketApplyResult &applied)
    {
        std::vector<ViewportId> retiredViewports;
        for (size_t i = 0; i < packet.commands.size(); ++i) {
            if (std::any_of(applied.skipped.begin(), applied.skipped.end(),
                            [&](const auto &s) { return s.source == CommandSource::PACKET && s.commandIndex == i; })) {
                continue;
            }
            std::visit(
                [&](const auto &cmd) {
                    using T = std::decay_t<decltype(cmd)>;
                    if constexpr (std::is_same_v<T, CreateViewport> || std::is_same_v<T, ResizeViewport>) {
                        if (const auto *vp = sceneStore.FindViewport(cmd.id)) {
                            UpdateOutput(*vp, packet.sequence);
                        }
                    } else if constexpr (std::is_same_v<T, DestroyViewport>) {
                        failedOutputs.erase(cmd.id.index);
                        PendingRetirement item;
                        item.sequence = packet.sequence;
                        item.id       = cmd.id;
                        if (const auto it = outputs.find(cmd.id.index); it != outputs.end() && it->second->cpu.id == cmd.id) {
                            if (it->second->cpu.desc.kind == ViewportKind::NATIVE_WINDOW && it->second->surface.IsValid()) {
                                closingSurfaces[{cmd.id.index, cmd.id.generation}] = it->second->surface;
                            } else if (it->second->image.IsValid()) {
                                item.image = it->second->image;
                            }
                            outputs.erase(it);
                        }
                        pendingRetirements.push_back(std::move(item));
                        retiredViewports.push_back(cmd.id);
                    }
                },
                packet.commands[i]);
        }

        for (const auto &retired : applied.retirements) {
            if (const auto *vp = std::get_if<ViewportId>(&retired);
                vp && std::find(retiredViewports.begin(), retiredViewports.end(), *vp) != retiredViewports.end()) {
                continue;
            }
            PendingRetirement item;
            item.sequence = packet.sequence;
            item.id       = retired;
            if (const auto *vp = std::get_if<ViewportId>(&retired)) {
                failedOutputs.erase(vp->index);
                if (const auto it = outputs.find(vp->index); it != outputs.end() && it->second->cpu.id == *vp) {
                    if (it->second->cpu.desc.kind == ViewportKind::NATIVE_WINDOW && it->second->surface.IsValid()) {
                        closingSurfaces[{vp->index, vp->generation}] = it->second->surface;
                    } else if (it->second->image.IsValid()) {
                        item.image = it->second->image;
                    }
                    outputs.erase(it);
                }
            }
            pendingRetirements.push_back(std::move(item));
        }
        ProcessPendingRetirements();
    }

    void FrameOrchestrator::CompleteGpuFrame(InflightGpuFrame frame, const FrameCompletion *completion)
    {
        if (completion && completion->status != FrameCompletionStatus::COMPLETE) {
            const auto err = MapFrameError(completion->error);
            if (completion->status == FrameCompletionStatus::DEVICE_LOST || err.code == RendererErrorCode::DEVICE_LOST) {
                FailFatal(frame.sequence, err);
            } else {
                EmitFailureOnce(frame.sequence, err);
            }
            return;
        }

        bool                              readbackFailed = false;
        std::vector<FrameImageStatistics> statistics;
        for (auto &entry : frame.statistics) {
            const auto rbIt = bufferedReadbacks.find(entry.readbackId);
            if (rbIt == bufferedReadbacks.end() || !rbIt->second.succeeded || rbIt->second.payload.size() < entry.bytes) {
                readbackFailed = true;
                if (rbIt != bufferedReadbacks.end()) {
                    bufferedReadbacks.erase(rbIt);
                }
                continue;
            }
            const auto &bytes = rbIt->second.payload;
            for (uint64_t offset = 0; offset + 4 <= entry.bytes; offset += 4) {
                ++entry.statistics.bins[bytes[offset]];
                for (size_t channel = 0; channel < 4; ++channel) {
                    entry.statistics.channelSums[channel] += bytes[offset + channel];
                }
            }
            bufferedReadbacks.erase(rbIt);
            statistics.push_back(std::move(entry.statistics));
        }

        for (const auto &readback : frame.readbacks) {
            const auto rbIt = bufferedReadbacks.find(readback.requestId);
            if (rbIt == bufferedReadbacks.end() || !rbIt->second.succeeded) {
                readbackFailed = true;
                if (rbIt != bufferedReadbacks.end()) {
                    bufferedReadbacks.erase(rbIt);
                }
                continue;
            }
            PushEvent(ViewportReadback{frame.sequence, readback.viewport, readback.extent, readback.format, std::move(rbIt->second.payload)});
            bufferedReadbacks.erase(rbIt);
        }

        completedFrameCount.fetch_add(1u, std::memory_order_release);
        if (readbackFailed) {
            EmitFailureOnce(frame.sequence, {RendererErrorCode::INTERNAL_ERROR, "Readback completion failed"});
            return;
        }

        FrameGraphTelemetry telemetry   = completion ? completion->telemetry : FrameGraphTelemetry{};
        const auto         &cpu         = frame.cpuTelemetry;
        telemetry.prepareWorkers        = init.prepareWorkers;
        telemetry.encodeWorkers         = init.encodeWorkers;
        telemetry.prepareChunks         = cpu.prepareChunks;
        telemetry.prepareSerialFallback = cpu.prepareSerialFallback;
        telemetry.applyMs               = cpu.applyMs;
        telemetry.prepareMs             = cpu.prepareMs;
        telemetry.buildGraphMs          = cpu.buildGraphMs;
        telemetry.compileMs             = cpu.compileMs;
        telemetry.encodeWaitMs          = cpu.encodeWaitMs;
        telemetry.submitMs              = cpu.submitMs;
        telemetry.totalCpuMs            = cpu.applyMs + cpu.prepareMs + cpu.buildGraphMs + cpu.compileMs + cpu.encodeWaitMs + cpu.submitMs;
        telemetry.uploadPages           = cpu.uploadPages;
        telemetry.uploadCopyPasses      = cpu.uploadCopyPasses;
        telemetry.uploadBytes           = cpu.uploadBytes;
        telemetry.aliasingMode          = backend.GetTransientAliasingMode();
        PushEvent(FrameCompleted{frame.sequence, frame.serial, completion ? completion->gpuProfile : FrameGpuProfileResult{}, std::move(statistics),
                                 telemetry});
    }

    void FrameOrchestrator::DrainAsyncAndGpuCompletions()
    {
        std::array<FrameCompletion, 16> polled;
        const size_t                    polledCount = frameContext ? frameContext->PollCompleted(polled) : 0u;
        if (frameContext) {
            for (auto &rb : frameContext->ConsumeReadbacks()) {
                bufferedReadbacks[rb.requestId] = std::move(rb);
            }
        }

        if (!activePrepare && resourceManager && state.load(std::memory_order_acquire) == OrchestratorState::RUNNING) {
            const auto res = resourceManager->BeginFrameBoundary();
            if (const auto *err = std::get_if<FrameError>(&res); err && IsDeviceLostError(*err)) {
                FailFatal(0u, MapFrameError(*err));
            }
            for (auto &ev : resourceManager->DrainStateEvents()) {
                PushEvent(std::move(ev));
            }
        }

        const size_t reclaimed = backend.ReclaimRetired();
        if (reclaimed > 0u) {
            retiredCount.fetch_add(reclaimed, std::memory_order_release);
        }

        for (size_t i = 0; i < polledCount; ++i) {
            const auto &comp = polled[i];
            slotWaitBlocked  = false;
            const auto it =
                std::find_if(inflightGpu.begin(), inflightGpu.end(), [&](const InflightGpuFrame &f) { return f.serial == comp.token.serial; });
            if (it != inflightGpu.end()) {
                auto frame = std::move(*it);
                inflightGpu.erase(it);
                CompleteGpuFrame(std::move(frame), &comp);
            } else if (comp.status != FrameCompletionStatus::COMPLETE) {
                const auto err = MapFrameError(comp.error);
                if (comp.status == FrameCompletionStatus::DEVICE_LOST || IsDeviceLostError(comp.error) ||
                    err.code == RendererErrorCode::DEVICE_LOST) {
                    FailFatal(0u, err);
                }
            }
        }

        ProcessPendingRetirements();
    }

    void FrameOrchestrator::FinalizeCompletedPrepare()
    {
        if (!activePrepare || !activePrepare->done->load(std::memory_order_acquire)) {
            return;
        }
        auto        prep   = std::move(activePrepare);
        const auto &result = prep->group->Wait();
        prep->frozen.reset();
        sceneStore.WaitUntilUnfrozen();
        if (resourceManager) {
            resourceManager->EndPrepareReadScope();
        }
        ProcessPendingRetirements();
        prep->cpuTelemetry.prepareMs             = ElapsedMs(prep->prepareStart, Clock::now());
        prep->cpuTelemetry.prepareChunks         = result.parallelChunks;
        prep->cpuTelemetry.prepareSerialFallback = result.serialFallback;

        if (result.cancelled) {
            EmitFailureOnce(prep->sequence, {RendererErrorCode::INTERNAL_ERROR, "Prepare cancelled"});
            return;
        }
        if (!result.Succeeded()) {
            for (const auto &node : result.nodes) {
                if (node.state != PrepareNodeState::FAILED) {
                    continue;
                }
                SceneId failedScene{};
                for (const auto &[sysId, sId] : prep->program.sceneSystems) {
                    if (sysId == node.system) {
                        failedScene = sId;
                        break;
                    }
                }
                if (!failedScene.IsValid()) {
                    for (const auto &[sysId, viewIdx] : prep->program.viewSystems) {
                        if (sysId == node.system && viewIdx < prep->program.frame.views.size()) {
                            failedScene = prep->program.frame.views[viewIdx].view.scene;
                            break;
                        }
                    }
                }
                if (failedScene.IsValid()) {
                    if (std::find(pausedScenes.begin(), pausedScenes.end(), failedScene) == pausedScenes.end()) {
                        pausedScenes.push_back(failedScene);
                    }
                    PushEvent(ScenePrepareFailed{failedScene, prep->sequence, {RendererErrorCode::INTERNAL_ERROR, node.diagnostic}});
                }
            }
            EmitFailureOnce(prep->sequence, {RendererErrorCode::INTERNAL_ERROR, result.error});
            return;
        }
        auto collected = CollectPreparedScene(prep->program, result);
        if (const auto *err = std::get_if<RendererError>(&collected)) {
            EmitFailureOnce(prep->sequence, *err);
            return;
        }
        // Patch timing and extension payloads in-place before freezing to immutable shared ownership (zero deep copy).
        auto mutablePrepared          = std::move(std::get<std::unique_ptr<PreparedFrame>>(collected));
        mutablePrepared->timeSeconds  = prep->timeSeconds;
        mutablePrepared->deltaSeconds = prep->deltaSeconds;
        mutablePrepared->extensions   = std::move(prep->extensions);

        std::shared_ptr<const ISceneGeometryResolver> sceneGeometry;
        const bool                                    needSceneGeo =
            std::any_of(mutablePrepared->extensions.begin(), mutablePrepared->extensions.end(), [](const auto &p) { return p.requireSceneGeometry; });
        if (needSceneGeo && resourceManager) {
            sceneGeometry = resourceManager->CreateSceneGeometryResolverSnapshot();
        }
        std::shared_ptr<const PreparedFrame> frozenPrepared(std::move(mutablePrepared));

        readyPrepared.push_back(PreparedWork{
            prep->sequence,
            prep->timeSeconds,
            prep->deltaSeconds,
            std::move(frozenPrepared),
            std::move(prep->surfaceSnapshots),
            std::move(prep->readbacks),
            std::move(prep->outputVersions),
            std::move(prep->features),
            std::move(prep->sceneExtensions),
            std::move(sceneGeometry),
            prep->cpuTelemetry,
        });
    }

    void FrameOrchestrator::DiscardEncodingWork(const EncodingWork &work, const FrameError &error)
    {
        for (const auto &feature : work.features) {
            feature.lease->registration.feature->OnFrameDiscarded(work.sequence);
        }
        for (const auto &ext : work.sceneExtensions) {
            ext.lease->registration.extension->OnFrameDiscarded(work.sequence);
        }
        for (const auto &present : work.presents) {
            (void)backend.AbandonSurface(present.surface, present.acquireSerial);
        }
        if (work.slot.IsValid() && frameContext) {
            const auto discarded = frameContext->Discard(work.slot);
            if (const auto *err = std::get_if<FrameError>(&discarded); err && IsDeviceLostError(*err)) {
                FailFatal(work.sequence, MapFrameError(*err));
                return;
            }
            slotWaitBlocked = false;
        }
        if (IsDeviceLostError(error)) {
            FailFatal(work.sequence, MapFrameError(error));
        } else {
            EmitFailureOnce(work.sequence, MapFrameError(error));
        }
    }

    void FrameOrchestrator::TrySubmitReadyEncodes()
    {
        if (!activeEncode || state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            return;
        }
        auto collected = frameContext ? frameContext->TryCollect(activeEncode->ticket)
                                      : FrameCollectResult{FrameError{FrameErrorCode::UNSUPPORTED, "IFrameContext unavailable"}};
        if (std::holds_alternative<FramePending>(collected)) {
            activeEncode->polledPending = true;
            return;
        }
        auto work = std::move(activeEncode);
        if (auto *err = std::get_if<FrameError>(&collected)) {
            DiscardEncodingWork(*work, *err);
            return;
        }
        if (auto *failed = std::get_if<EncodingFailed>(&collected)) {
            DiscardEncodingWork(*work, failed->error);
            return;
        }
        if (std::holds_alternative<EncodingCancelled>(collected)) {
            DiscardEncodingWork(*work, FrameError{FrameErrorCode::ENCODE_FAILED, "Frame encoding cancelled"});
            return;
        }
        auto      &recording            = std::get<std::unique_ptr<RecordedFrame>>(collected);
        const auto collectedTime        = Clock::now();
        work->cpuTelemetry.encodeWaitMs = ElapsedMs(work->dispatchTime, collectedTime);
        auto submitted                  = frameContext ? frameContext->Submit(recording, work->presents, work->readbackRequests)
                                                       : FrameSubmitResult{SubmissionRejected{FrameError{FrameErrorCode::UNSUPPORTED, "IFrameContext unavailable"}}};
        work->cpuTelemetry.submitMs     = ElapsedMs(collectedTime, Clock::now());
        if (const auto *accepted = std::get_if<SubmissionAccepted>(&submitted)) {
            lastSubmittedSerial = accepted->token.serial;
            submittedFrameCount.fetch_add(1u, std::memory_order_release);
            for (const auto &feature : work->features) {
                feature.lease->registration.feature->OnFrameSubmitted(work->sequence);
            }
            for (const auto &ext : work->sceneExtensions) {
                ext.lease->registration.extension->OnFrameCommitted(work->sequence);
            }
            for (const auto &output : work->offscreenOutputs) {
                output->initialized         = true;
                output->lastSubmittedSerial = accepted->token.serial;
            }
            std::vector<SurfaceHandle> submittedSurfaces;
            submittedSurfaces.reserve(work->presents.size());
            for (const auto &present : work->presents) {
                submittedSurfaces.push_back(present.surface);
            }
            inflightGpu.push_back(InflightGpuFrame{
                work->sequence,
                accepted->token.serial,
                std::move(work->readbacks),
                std::move(work->statistics),
                work->cpuTelemetry,
                std::move(work->retainedOwners),
                std::move(submittedSurfaces),
            });
        } else {
            const auto err = std::get<SubmissionRejected>(submitted).error;
            recording.reset();
            DiscardEncodingWork(*work, err);
        }
    }

    void FrameOrchestrator::ComposeProductionFrame(PreparedWork work, BackendFrameSlot slot)
    {
        const auto buildStart = Clock::now();
        frameBuilder.ResetKeepingCapacity(graphPool.get());
        std::vector<AcquiredSurface> acquiredSurfaces;
        auto                         enc = std::make_unique<EncodingWork>();
        enc->sequence                    = work.sequence;
        enc->slot                        = slot;
        enc->features                    = work.features;
        enc->sceneExtensions             = work.sceneExtensions;
        enc->cpuTelemetry                = work.cpuTelemetry;

        const auto fail = [&](const FrameError &error) {
            for (const auto &surf : acquiredSurfaces) {
                (void)backend.AbandonSurface(surf.snapshot.surface, surf.acquired.acquireSerial);
            }
            acquiredSurfaces.clear();
            frameBuilder.ResetKeepingCapacity(graphPool.get());
            DiscardEncodingWork(*enc, error);
        };

        FrameBuildInputs inputs{};
        inputs.slot          = slot;
        inputs.prepared      = work.prepared;
        inputs.sceneGeometry = work.sceneGeometry;

        // 1. Prepare active scene extensions and frame features.
        {
            FeaturePrepareContextImpl preparation(backend, GetInfo(), inputs, featureResources);
            std::erase_if(work.features, [](const auto &f) { return !f.CanBuild(); });
            std::erase_if(work.sceneExtensions, [](const auto &e) { return !e.CanBuild(); });
            enc->features        = work.features;
            enc->sceneExtensions = work.sceneExtensions;
            for (const auto &use : work.sceneExtensions) {
                const auto &ext        = use.lease->registration.extension;
                const bool  hasPayload = std::any_of(inputs.prepared->extensions.begin(), inputs.prepared->extensions.end(),
                                                     [&](const auto &payload) { return payload.feature == ext->GetName(); });
                const bool  wantsWithoutPayload =
                    !hasPayload && std::any_of(inputs.prepared->views.begin(), inputs.prepared->views.end(),
                                               [&](const auto &v) { return ext->WantsBuildWithoutPayload(v.view.output); });
                if (!hasPayload && !wantsWithoutPayload) {
                    continue;
                }
                preparation.SetActiveOwner(use.lease->registration.id);
                if (const auto res = ext->OnPrepare(preparation); std::holds_alternative<FrameError>(res)) {
                    fail(std::get<FrameError>(res));
                    return;
                }
                inputs.sceneExtensions.push_back({use.lease->scene->registration.name, ext});
            }
            for (const auto &feature : work.features) {
                preparation.SetActiveOwner(feature.lease->registration.id);
                if (const auto res = feature.lease->registration.feature->Prepare(preparation); std::holds_alternative<FrameError>(res)) {
                    fail(std::get<FrameError>(res));
                    return;
                }
            }
        }

        // 2. Acquire needed native window surfaces (skipping unavailable / zero-extent windows cleanly).
        const auto needsOutput = [&](ViewportId id) {
            const auto enabled = [&](Name name) {
                return std::any_of(work.features.begin(), work.features.end(),
                                   [&](const auto &feature) { return feature.lease->registration.name == name; });
            };
            return std::any_of(inputs.prepared->views.begin(), inputs.prepared->views.end(), [&](const auto &v) { return v.view.output == id; }) ||
                   std::any_of(inputs.prepared->extensions.begin(), inputs.prepared->extensions.end(), [&](const auto &payload) {
                       return enabled(payload.feature) && std::find(payload.outputs.begin(), payload.outputs.end(), id) != payload.outputs.end();
                   });
        };

        std::erase_if(work.features, [](const auto &f) { return !f.CanBuild(); });
        std::erase_if(work.sceneExtensions, [](const auto &e) { return !e.CanBuild(); });
        std::erase_if(inputs.sceneExtensions, [&](const auto &entry) {
            return std::none_of(work.sceneExtensions.begin(), work.sceneExtensions.end(),
                                [&](const auto &use) { return use.lease->registration.extension == entry.extension; });
        });
        std::erase_if(work.surfaceSnapshots, [&](const auto &snap) { return !needsOutput(snap.viewport); });

        for (const auto &snap : work.surfaceSnapshots) {
            if (!snap.surface.IsValid()) {
                continue;
            }
            const auto acquired = backend.AcquireSurface(snap.surface);
            if (acquired.status == PresentationStatus::READY && acquired.acquired.image.IsValid() && acquired.acquired.acquireSerial != 0) {
                const auto &acq = acquired.acquired;
                if (acq.extent.width == snap.extent.width && acq.extent.height == snap.extent.height && acq.format == snap.format &&
                    acq.transform == snap.transform && acq.revision == snap.surfaceRevision) {
                    acquiredSurfaces.push_back({snap, acq});
                } else {
                    (void)backend.AbandonSurface(snap.surface, acq.acquireSerial);
                }
            } else if (acquired.status == PresentationStatus::FAILED || acquired.status == PresentationStatus::SURFACE_LOST ||
                       acquired.error.code == GpuErrorCode::DEVICE_LOST) {
                ReportSurfaceError(snap.viewport, acquired.status, acquired.error, work.sequence);
                if (acquired.error.code == GpuErrorCode::DEVICE_LOST) {
                    fail(FrameError{FrameErrorCode::DEVICE_LOST, "Surface acquire observed device lost", acquired.error});
                    return;
                }
            }
        }

        // 3. Create FrameComposer backed directly by RenderResourceManager (lazy handle-based imports).
        FrameComposer composer(backend, frameBuilder, inputs, &samplerCache, backendAnchor, resourceManager.get(), &featureResources, frameContext,
                               &composerScratch);

        // 4. Import frame outputs (native surfaces and offscreen targets).
        for (const auto &[index, version] : work.outputVersions) {
            auto &output = *version;
            if (!needsOutput(output.cpu.id)) {
                continue;
            }
            FrameGraphImage  image{};
            Extent2D         extent          = output.cpu.desc.extent;
            SurfaceTransform transform       = SurfaceTransform::IDENTITY;
            uint64_t         surfaceRevision = 0;
            if (output.cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                const auto borrowed = std::find_if(acquiredSurfaces.begin(), acquiredSurfaces.end(),
                                                   [&](const auto &item) { return item.snapshot.viewport == output.cpu.id; });
                if (borrowed == acquiredSurfaces.end()) {
                    continue;
                }
                image.image                = borrowed->acquired.image;
                image.surface              = borrowed->snapshot.surface;
                image.surfaceAcquireSerial = borrowed->acquired.acquireSerial;
                image.descriptor.imageType = ImageType::IMAGE_2D;
                image.descriptor.format    = borrowed->acquired.format;
                image.descriptor.extent    = {borrowed->acquired.extent.width, borrowed->acquired.extent.height, 1};
                image.descriptor.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
                image.initial              = ImageLayout::UNDEFINED;
                image.final                = ImageLayout::PRESENT;
                image.initialized          = false;
                extent                     = borrowed->acquired.extent;
                transform                  = borrowed->acquired.transform;
                surfaceRevision            = borrowed->acquired.revision;
            } else {
                if (!extent.width || !extent.height || !output.image.IsValid()) {
                    continue;
                }
                image.image       = output.image;
                image.descriptor  = output.descriptor;
                image.initial     = output.initialized ? ImageLayout::GENERAL : ImageLayout::UNDEFINED;
                image.final       = ImageLayout::GENERAL;
                image.initialized = output.initialized;
            }
            const auto format   = image.descriptor.format;
            const auto imported = frameBuilder.Import(std::move(image));
            if (const auto *error = std::get_if<FrameError>(&imported)) {
                fail(*error);
                return;
            }
            const FrameOutputInfo outputInfo{output.cpu.id, surfaceRevision, extent, format};
            inputs.outputs.push_back(outputInfo);
            composer.AddOutput({outputInfo, std::get<GraphImageHandle>(imported), output.cpu.revision, transform, false},
                               output.cpu.desc.kind == ViewportKind::OFFSCREEN);
        }

        // 5. Execute registered feature BuildView and BuildFrame passes.
        enc->features        = work.features;
        enc->sceneExtensions = work.sceneExtensions;
        for (const auto &sourceView : inputs.prepared->views) {
            const auto target = composer.GetOutput(sourceView.view.output);
            if (!target) {
                continue;
            }
            const auto itemUnavailable = [&](const PreparedDrawItem &item) {
                if (!resourceManager) {
                    return true;
                }
                const auto *meshSlot = resourceManager->FindMeshReadOnly(item.mesh);
                const auto *matSlot  = resourceManager->FindMaterialInstanceReadOnly(item.material);
                return !meshSlot || !meshSlot->vertexBuffer.IsValid() || !matSlot || matSlot->state == ResidencyState::EVICTING;
            };
            const bool needsFilter = std::any_of(sourceView.preparedDraws.begin(), sourceView.preparedDraws.end(), itemUnavailable) ||
                                     std::any_of(sourceView.preparedShadowCasters.begin(), sourceView.preparedShadowCasters.end(), itemUnavailable);
            std::optional<PreparedViewData> filteredCopy;
            const PreparedViewData         *activeView = &sourceView;
            if (needsFilter) {
                filteredCopy.emplace(sourceView);
                std::erase_if(filteredCopy->preparedDraws, itemUnavailable);
                std::erase_if(filteredCopy->preparedShadowCasters, itemUnavailable);
                activeView = &*filteredCopy;
            }
            for (const auto &feature : work.features) {
                composer.SetActiveFeatureOwner(feature.lease->registration.id);
                if (const auto built = feature.lease->registration.feature->BuildView(composer, *activeView);
                    std::holds_alternative<FrameError>(built)) {
                    fail(std::get<FrameError>(built));
                    return;
                }
            }
        }
        for (const auto &payload : inputs.prepared->extensions) {
            const auto feature = std::find_if(work.features.begin(), work.features.end(),
                                              [&](const auto &entry) { return entry.lease->registration.name == payload.feature; });
            if (feature == work.features.end()) {
                continue;
            }
            composer.SetActiveFeatureOwner(feature->lease->registration.id);
            if (const auto built = feature->lease->registration.feature->BuildFrame(composer, payload); std::holds_alternative<FrameError>(built)) {
                fail(std::get<FrameError>(built));
                return;
            }
        }

        // 6. Finalize outputs, collect presents, abandon unused surfaces, append stats & readbacks.
        std::map<uint32_t, GraphImageHandle> renderedImages;
        for (const auto &[index, version] : work.outputVersions) {
            const auto target = composer.GetOutput(version->cpu.id);
            if (target && target->exportRequested) {
                renderedImages[index] = target->color;
                if (version->cpu.desc.kind == ViewportKind::OFFSCREEN) {
                    enc->offscreenOutputs.push_back(version);
                } else if (version->cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                    const auto acquired = std::find_if(acquiredSurfaces.begin(), acquiredSurfaces.end(),
                                                       [&](const auto &item) { return item.snapshot.viewport == version->cpu.id; });
                    if (acquired != acquiredSurfaces.end()) {
                        enc->presents.push_back({acquired->snapshot.surface, acquired->acquired.acquireSerial});
                    }
                }
            } else if (version->cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                const auto acquired = std::find_if(acquiredSurfaces.begin(), acquiredSurfaces.end(),
                                                   [&](const auto &item) { return item.snapshot.viewport == version->cpu.id; });
                if (acquired != acquiredSurfaces.end()) {
                    (void)backend.AbandonSurface(acquired->snapshot.surface, acquired->acquired.acquireSerial);
                }
            }
        }
        acquiredSurfaces.clear();

        if (!work.features.empty() || !work.sceneExtensions.empty()) {
            auto owners         = std::make_shared<const FeatureOwners>(FeatureOwners{std::move(work.features), std::move(work.sceneExtensions)});
            enc->retainedOwners = owners;
            if (const auto retained = frameBuilder.KeepAlive(std::move(owners)); std::holds_alternative<FrameError>(retained)) {
                fail(std::get<FrameError>(retained));
                return;
            }
        }

        enc->statistics                    = composer.TakeImageStatistics();
        const auto uploadStats             = composer.GetUploadTelemetry();
        enc->cpuTelemetry.uploadPages      = uploadStats.pages;
        enc->cpuTelemetry.uploadCopyPasses = uploadStats.copyPasses;
        enc->cpuTelemetry.uploadBytes      = uploadStats.bytes;

        uint64_t readbackBytes = 0;
        for (auto &stat : enc->statistics) {
            readbackBytes += stat.bytes;
        }
        if (readbackBytes > init.maxPendingResourceBytes) {
            fail(FrameError{FrameErrorCode::OUT_OF_MEMORY, "Statistics exceed the frame readback budget"});
            return;
        }
        for (auto &stat : enc->statistics) {
            const uint64_t reqId = nextReadbackId++;
            stat.readbackId      = reqId;
            ReadbackRequest req{};
            req.requestId = reqId;
            req.kind      = ReadbackKind::BUFFER;
            req.buffer    = stat.buffer;
            req.offset    = 0;
            req.size      = stat.bytes;
            enc->readbackRequests.push_back(req);
        }
        for (const auto id : work.readbacks) {
            const auto found = work.outputVersions.find(id.index);
            if (found == work.outputVersions.end() || found->second->cpu.id != id || found->second->cpu.desc.kind != ViewportKind::OFFSCREEN ||
                !renderedImages.contains(id.index) || !found->second->image.IsValid() ||
                (found->second->cpu.desc.format != PixelFormat::RGBA8_UNORM && found->second->cpu.desc.format != PixelFormat::RGBA8_SRGB)) {
                fail(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Readback requires a rendered RGBA8 offscreen viewport"});
                return;
            }
            const auto     extent = found->second->cpu.desc.extent;
            const uint64_t pixels = uint64_t(extent.width) * extent.height;
            if (pixels > (init.maxPendingResourceBytes - readbackBytes) / 4) {
                fail(FrameError{FrameErrorCode::OUT_OF_MEMORY, "Readback byte budget exceeded"});
                return;
            }
            readbackBytes += pixels * 4;
            const uint64_t  reqId = nextReadbackId++;
            ReadbackRequest req{};
            req.requestId = reqId;
            req.kind      = ReadbackKind::IMAGE;
            req.image     = found->second->image;
            req.extent    = {extent.width, extent.height, 1};
            req.subRange  = {0, 1, 0, 1, AspectFlagBit::COLOR_BIT};
            enc->readbackRequests.push_back(req);
            enc->readbacks.push_back({reqId, id, extent, found->second->cpu.desc.format});
        }

        enc->cpuTelemetry.buildGraphMs = ElapsedMs(buildStart, Clock::now());

        // 7. Freeze into pooled FrozenFrameGraph, compile, and dispatch parallel encoding on RenderWorkerPool.
        auto frozen = frameBuilder.Freeze(graphPool.get());
        if (const auto *err = std::get_if<FrameError>(&frozen)) {
            fail(*err);
            return;
        }
        const auto compileStart     = Clock::now();
        auto       compiled         = frameContext ? frameContext->Compile(slot, std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen)))
                                                   : FrameCompileResult{FrameError{FrameErrorCode::UNSUPPORTED, "IFrameContext unavailable"}};
        enc->cpuTelemetry.compileMs = ElapsedMs(compileStart, Clock::now());
        if (std::holds_alternative<FrameNoWork>(compiled)) {
            for (const auto &feature : enc->features) {
                feature.lease->registration.feature->OnFrameDiscarded(enc->sequence);
            }
            for (const auto &ext : enc->sceneExtensions) {
                ext.lease->registration.extension->OnFrameDiscarded(enc->sequence);
            }
            frameBuilder.ResetKeepingCapacity(graphPool.get());
            for (const auto &present : enc->presents) {
                (void)backend.AbandonSurface(present.surface, present.acquireSerial);
            }
            enc->presents.clear();
            const auto discarded = frameContext ? frameContext->Discard(slot) : FrameOperationResult{FrameOperationComplete{}};
            if (const auto *err = std::get_if<FrameError>(&discarded); err && IsDeviceLostError(*err)) {
                FailFatal(enc->sequence, MapFrameError(*err));
                return;
            }
            slotWaitBlocked = false;
            FrameGraphTelemetry telemetry{};
            telemetry.prepareWorkers        = init.prepareWorkers;
            telemetry.encodeWorkers         = init.encodeWorkers;
            telemetry.prepareChunks         = enc->cpuTelemetry.prepareChunks;
            telemetry.prepareSerialFallback = enc->cpuTelemetry.prepareSerialFallback;
            telemetry.applyMs               = enc->cpuTelemetry.applyMs;
            telemetry.prepareMs             = enc->cpuTelemetry.prepareMs;
            telemetry.buildGraphMs          = enc->cpuTelemetry.buildGraphMs;
            telemetry.compileMs             = enc->cpuTelemetry.compileMs;
            telemetry.totalCpuMs            = telemetry.applyMs + telemetry.prepareMs + telemetry.buildGraphMs + telemetry.compileMs;
            telemetry.aliasingMode          = backend.GetTransientAliasingMode();
            completedFrameCount.fetch_add(1u, std::memory_order_release);
            PushEvent(FrameCompleted{enc->sequence, 0u, {}, {}, telemetry});
            return;
        }
        if (const auto *err = std::get_if<FrameError>(&compiled)) {
            fail(*err);
            return;
        }
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = frameContext ? frameContext->Dispatch(plan, threads ? threads->FrameWorkerPool() : nullptr)
                                       : FrameDispatchResult{FrameError{FrameErrorCode::UNSUPPORTED, "IFrameContext unavailable"}};
        if (const auto *err = std::get_if<FrameError>(&dispatched)) {
            plan.reset();
            fail(*err);
            return;
        }
        enc->dispatchTime = Clock::now();
        enc->ticket       = std::get<EncodingTicket>(dispatched);
        activeEncode      = std::move(enc);
    }

    void FrameOrchestrator::TryComposeAndDispatchEncode()
    {
        while (state.load(std::memory_order_acquire) == OrchestratorState::RUNNING && !readyPrepared.empty() && !activeEncode) {
            auto slotRes = frameContext ? frameContext->BeginSlot()
                                        : BeginBackendSlotResult{FrameError{FrameErrorCode::UNSUPPORTED, "IFrameContext unavailable"}};
            if (std::holds_alternative<FrameBusy>(slotRes)) {
                slotWaitBlocked = true;
                break;
            }
            slotWaitBlocked = false;
            if (const auto *err = std::get_if<FrameError>(&slotRes)) {
                auto dropped = std::move(readyPrepared.front());
                readyPrepared.pop_front();
                if (IsDeviceLostError(*err)) {
                    FailFatal(dropped.sequence, MapFrameError(*err));
                } else {
                    EmitFailureOnce(dropped.sequence, MapFrameError(*err));
                }
                continue;
            }
            auto work = std::move(readyPrepared.front());
            readyPrepared.pop_front();
            ComposeProductionFrame(std::move(work), std::get<BackendFrameSlot>(slotRes));
        }
    }

    void FrameOrchestrator::TryApplyAndDispatchPrepare()
    {
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING || activePrepare || readyPrepared.size() >= init.maxPendingPackets) {
            return;
        }
        QueuedPacket queued;
        {
            std::lock_guard lock(queueMutex);
            if (pendingPackets.empty()) {
                return;
            }
            queued = std::move(pendingPackets.front());
            pendingPackets.pop_front();
        }
        auto          &packet     = *queued.packet;
        const uint64_t seq        = packet.sequence;
        const auto     applyStart = Clock::now();

        if (!queued.resourceOps.empty() && resourceManager) {
            const auto res = resourceManager->ApplyResourceOps(queued.resourceOps);
            for (auto &ev : resourceManager->DrainStateEvents()) {
                PushEvent(std::move(ev));
            }
            if (const auto *err = std::get_if<FrameError>(&res)) {
                if (IsDeviceLostError(*err)) {
                    FailFatal(seq, MapFrameError(*err));
                    return;
                }
                if (err->code == FrameErrorCode::INVALID_ARGUMENT) {
                    EmitFailureOnce(seq, RendererError{RendererErrorCode::INVALID_PACKET, err->message});
                    return;
                }
                EmitFailureOnce(seq, MapFrameError(*err));
                return;
            }
        }

        if (const auto err = ValidatePacketOnCoordinator(packet)) {
            EmitFailureOnce(seq, *err);
            return;
        }

        auto applied = sceneStore.Apply(packet, nullptr, true);
        if (!applied.Succeeded()) {
            EmitFailureOnce(seq, applied.error.value_or(RendererError{RendererErrorCode::INVALID_PACKET, "Packet apply failed"}));
            return;
        }
        features.Apply(packet);
        PushEvent(PacketApplied{seq});

        for (const auto changed : applied.changedScenes) {
            std::erase(pausedScenes, changed);
        }
        for (size_t i = 0; i < packet.commands.size(); ++i) {
            if (std::any_of(applied.skipped.begin(), applied.skipped.end(),
                            [&](const auto &s) { return s.source == CommandSource::PACKET && s.commandIndex == i; })) {
                continue;
            }
            std::visit(
                [&](const auto &cmd) {
                    using T = std::decay_t<decltype(cmd)>;
                    if constexpr (std::is_same_v<T, CreateView> || std::is_same_v<T, UpdateView>) {
                        if (const auto *v = sceneStore.FindView(cmd.id)) {
                            std::erase(pausedScenes, v->desc.scene);
                        }
                    }
                },
                packet.commands[i]);
        }
        std::erase_if(pausedScenes, [&](SceneId id) { return !sceneStore.FindScene(id); });

        ApplyViewportCommands(packet, applied);
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            EmitFailureOnce(seq, terminalError.value_or(RendererError{RendererErrorCode::DEVICE_LOST, "Device lost during viewport update"}));
            return;
        }
        SnapshotOutputs(seq);
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            EmitFailureOnce(seq, terminalError.value_or(RendererError{RendererErrorCode::DEVICE_LOST, "Device lost during output snapshot"}));
            return;
        }

        if (activeEncode) {
            overlappedPrepareCount.fetch_add(1u, std::memory_order_relaxed);
        }

        const uint32_t parity = nextPrepareParity;
        nextPrepareParity ^= 1u;
        threads->ResetPrepareArena(parity);

        std::vector<ViewportId> geometryOutputs;
        std::vector<ViewportId> conservativeOutputs;
        for (const auto &ext : packet.extensions) {
            if (ext.requireSceneGeometry) {
                geometryOutputs.insert(geometryOutputs.end(), ext.outputs.begin(), ext.outputs.end());
            }
            if (ext.conservativeRasterVisibility) {
                conservativeOutputs.insert(conservativeOutputs.end(), ext.outputs.begin(), ext.outputs.end());
            }
        }

        auto frozen = sceneStore.Freeze();
        if (!frozen) {
            EmitFailureOnce(seq, {RendererErrorCode::NOT_READY, "Scene store failed to freeze"});
            return;
        }
        for (const auto &input : frozen->Views()) {
            const auto clip = input.view.desc.projection * input.view.desc.view;
            if (!std::all_of(std::begin(clip.v), std::end(clip.v), [](float value) { return std::isfinite(value); })) {
                const auto id = input.view.desc.scene;
                if (std::find(pausedScenes.begin(), pausedScenes.end(), id) == pausedScenes.end()) {
                    pausedScenes.push_back(id);
                    PushEvent(ScenePrepareFailed{id, seq, {RendererErrorCode::INVALID_ARGUMENT, "View projection overflows"}});
                }
            }
        }
        auto built = BuildPreparedSceneProgram(*frozen, 64u, pausedScenes, geometryOutputs, conservativeOutputs, resourceManager.get());
        if (const auto *err = std::get_if<RendererError>(&built)) {
            frozen.reset();
            sceneStore.WaitUntilUnfrozen();
            EmitFailureOnce(seq, *err);
            return;
        }

        auto prep                  = std::make_unique<ActivePrepare>();
        prep->sequence             = seq;
        prep->parity               = parity;
        prep->timeSeconds          = packet.timeSeconds;
        prep->deltaSeconds         = packet.deltaSeconds;
        prep->extensions           = std::move(packet.extensions);
        prep->readbacks            = std::move(packet.readbacks);
        prep->surfaceSnapshots     = latestSurfaceSnapshots;
        prep->outputVersions       = outputs;
        prep->features             = features.Snapshot(false);
        prep->sceneExtensions      = features.SnapshotExtensions();
        prep->frozen               = std::move(frozen);
        prep->program              = std::move(std::get<PreparedSceneProgram>(built));
        prep->cpuTelemetry.applyMs = ElapsedMs(applyStart, Clock::now());
        prep->prepareStart         = Clock::now();

        if (resourceManager) {
            resourceManager->BeginPrepareReadScope();
        }
        auto               doneFlag  = prep->done;
        CoordinatorWakeup *wakeup    = &threads->Wakeup();
        auto               submitted = prepareScheduler->Submit(
            *prep->frozen, prep->program.work.systems, std::move(prep->program.work.kernel), prep->program.work.partitions,
            prep->program.work.outputs,
            [doneFlag = std::move(doneFlag), wakeup]() {
                doneFlag->store(true, std::memory_order_release);
                wakeup->Wake(CoordinatorWakeBit::PREPARE_DONE);
            },
            parity);
        if (!submitted.Accepted()) {
            prep->frozen.reset();
            sceneStore.WaitUntilUnfrozen();
            if (resourceManager) {
                resourceManager->EndPrepareReadScope();
            }
            EmitFailureOnce(seq, submitted.error.value_or(RendererError{RendererErrorCode::INTERNAL_ERROR, "Prepare submit failed"}));
            return;
        }

        prep->group   = std::move(submitted.group);
        activePrepare = std::move(prep);
    }

    void FrameOrchestrator::ShutdownCoordinator(bool failed)
    {
        if (!failed) {
            state.store(OrchestratorState::DRAINING, std::memory_order_release);
        }
        if (resourceHost) {
            resourceHost->Close();
        }
        std::deque<QueuedPacket> droppedPackets;
        {
            std::lock_guard lock(queueMutex);
            queueClosed = true;
            droppedPackets.swap(pendingPackets);
        }
        if (terminalError) {
            for (const auto &queued : droppedPackets) {
                if (queued.packet) {
                    EmitFailureOnce(queued.packet->sequence, *terminalError);
                }
            }
        }
        droppedPackets.clear();

        // Drain active Prepare and cancel/drain active Encode cleanly.
        while (activePrepare || activeEncode) {
            FinalizeCompletedPrepare();
            if (activeEncode) {
                if (frameContext) {
                    (void)frameContext->Cancel(activeEncode->ticket);
                }
                auto res = frameContext ? frameContext->TryCollect(activeEncode->ticket) : FrameCollectResult{EncodingCancelled{}};
                if (!std::holds_alternative<FramePending>(res)) {
                    if (auto *rec = std::get_if<std::unique_ptr<RecordedFrame>>(&res)) {
                        rec->reset();
                    }
                    for (const auto &present : activeEncode->presents) {
                        (void)backend.AbandonSurface(present.surface, present.acquireSerial);
                    }
                    if (activeEncode->slot.IsValid() && frameContext) {
                        (void)frameContext->Discard(activeEncode->slot);
                    }
                    for (const auto &feature : activeEncode->features) {
                        feature.lease->registration.feature->OnFrameDiscarded(activeEncode->sequence);
                    }
                    for (const auto &ext : activeEncode->sceneExtensions) {
                        ext.lease->registration.extension->OnFrameDiscarded(activeEncode->sequence);
                    }
                    if (terminalError) {
                        EmitFailureOnce(activeEncode->sequence, *terminalError);
                    }
                    activeEncode.reset();
                }
            }
            if (activePrepare || activeEncode) {
                (void)threads->Wakeup().WaitFor(std::chrono::milliseconds(50));
            }
        }
        if (terminalError) {
            for (const auto &work : readyPrepared) {
                EmitFailureOnce(work.sequence, *terminalError);
            }
        }
        readyPrepared.clear();

        if (frameContext != nullptr) {
            frameContext->WaitIdle();
        }
        DrainAsyncAndGpuCompletions();
        bool backendIsIdle = false;
        if (ownedFrameContext != nullptr || (resourceManager && resourceManager->HasInflightUploads())) {
            backend.WaitIdle();
            DrainAsyncAndGpuCompletions();
            backendIsIdle = (ownedFrameContext != nullptr);
        }
        if (terminalError) {
            for (const auto &frame : inflightGpu) {
                EmitFailureOnce(frame.sequence, *terminalError);
            }
        }
        inflightGpu.clear();
        bufferedReadbacks.clear();
        ProcessPendingRetirements();

        const RetireSet shutdownRetire    = backendIsIdle ? RetireSet{} : backend.CaptureRetireSet();
        const bool      destroyImmediate  = backendIsIdle || backend.IsRetired(shutdownRetire);
        IRenderBackend *rawBackend        = &backend;
        const auto      retireOutputImage = [&](ImageHandle img) {
            if (!img.IsValid()) {
                return;
            }
            if (destroyImmediate) {
                (void)backend.DestroyImage(img);
            } else {
                backend.EnqueueRetire(shutdownRetire, [rawBackend, img]() { (void)rawBackend->DestroyImage(img); });
            }
        };
        const auto retireOutputSurface = [&](SurfaceHandle surf) {
            if (!surf.IsValid()) {
                return;
            }
            if (destroyImmediate) {
                (void)backend.DestroySurface(surf);
            } else {
                backend.EnqueueRetire(shutdownRetire, [rawBackend, surf]() { (void)rawBackend->DestroySurface(surf); });
            }
        };

        // Destroy or retire all remaining viewport outputs & closing surfaces.
        for (const auto &[idx, output] : outputs) {
            retireOutputImage(output->image);
            retireOutputSurface(output->surface);
        }
        outputs.clear();
        for (const auto &[key, surf] : closingSurfaces) {
            retireOutputSurface(surf);
        }
        closingSurfaces.clear();
        closedSurfaces.clear();
        latestSurfaceSnapshots.clear();

        features.Shutdown();
        for (const auto retiredId : features.CollectRetired()) {
            (void)RetireFeatureResources(retiredId);
            PushEvent(RenderFeatureRetired{retiredId});
        }
        (void)RetireAllFeatureResources(backendIsIdle);
        samplerCache.Clear(backendIsIdle);
        frameBuilder.ResetKeepingCapacity();
        composerScratch.ResetKeepingCapacity();
        if (uploadCompletionListenerId != 0u) {
            backend.RemoveUploadCompletionListener(uploadCompletionListenerId);
            uploadCompletionListenerId = 0u;
        }

        if (resourceManager) {
            resourceManager->Shutdown(backendIsIdle);
            resourceManager.reset();
        }
        while (const size_t reclaimed = backend.ReclaimRetired()) {
            retiredCount.fetch_add(reclaimed, std::memory_order_relaxed);
        }
        if (backendAnchor) {
            backendAnchor->Detach();
        }
        ReleaseFrameContext();
        prepareScheduler.reset();
        threads->Shutdown();

        bool emitStopped = false;
        {
            std::lock_guard lock(shutdownStateMutex);
            coordinatorCleanedUp = true;
            if (!failed || shutdownRequested.load(std::memory_order_acquire)) {
                state.store(OrchestratorState::STOPPED, std::memory_order_release);
                emitStopped = true;
            }
        }
        if (emitStopped) {
            PushEvent(RendererStopped{});
        }
    }

    void FrameOrchestrator::RunLoop()
    {
        auto mgrCreated = RenderResourceManager::Create(backend, init.resourceBudget);
        if (const auto *err = std::get_if<FrameError>(&mgrCreated)) {
            ReleaseFrameContext();
            {
                std::lock_guard lock(shutdownStateMutex);
                coordinatorCleanedUp = true;
                state.store(OrchestratorState::FAILED, std::memory_order_release);
            }
            {
                std::lock_guard lock(startMutex);
                startError = MapFrameError(*err);
                started    = true;
            }
            startCv.notify_one();
            return;
        }
        resourceManager = std::move(std::get<std::unique_ptr<RenderResourceManager>>(mgrCreated));
        resourceManager->SetResourceHost(resourceHost);
        if (frameContext) {
            frameContext->SetCompletionNotify([this]() { threads->Wakeup().Wake(CoordinatorWakeBit::GPU_COMPLETED); });
        }
        uploadCompletionListenerId = backend.AddUploadCompletionListener([this]() { threads->Wakeup().Wake(CoordinatorWakeBit::GPU_COMPLETED); });
        state.store(OrchestratorState::RUNNING, std::memory_order_release);
        {
            std::lock_guard lock(startMutex);
            started = true;
        }
        startCv.notify_one();

        bool exitedFatal = false;
        for (;;) {
            SyncRuntimeSwitches();
            FinalizeCompletedPrepare();
            DrainAsyncAndGpuCompletions();
            TrySubmitReadyEncodes();
            TryComposeAndDispatchEncode();
            TryApplyAndDispatchPrepare();

            bool hasPendingPackets = false;
            {
                std::lock_guard lock(queueMutex);
                hasPendingPackets = !pendingPackets.empty();
            }
            const bool running = (state.load(std::memory_order_acquire) == OrchestratorState::RUNNING);

            if (!running) {
                exitedFatal = true;
                break;
            }
            if (shutdownRequested.load(std::memory_order_acquire)) {
                // Drain accepted packets cleanly while healthy; exit once drained.
                if (!hasPendingPackets && !activePrepare && readyPrepared.empty() && !activeEncode) {
                    break;
                }
                if (slotWaitBlocked) {
                    if (frameContext != nullptr) {
                        frameContext->WaitIdle();
                    }
                    DrainAsyncAndGpuCompletions();
                    slotWaitBlocked = false;
                }
            }

            const bool canComposeNow     = !readyPrepared.empty() && !activeEncode && !slotWaitBlocked;
            const bool encodeReadyToPoll = activeEncode != nullptr && !activeEncode->polledPending;
            const bool canAdvanceNow     = (activePrepare && activePrepare->done->load(std::memory_order_acquire)) || encodeReadyToPoll ||
                                       (!activePrepare && readyPrepared.size() < init.maxPendingPackets && hasPendingPackets) || canComposeNow;
            if (!canAdvanceNow) {
                // Rely on native completion/upload notifies; sleep unbounded while idle and use only a coarse safety timeout.
                const bool hasActiveAsyncWork = !inflightGpu.empty() || activeEncode != nullptr || !closingSurfaces.empty() ||
                                                !pendingRetirements.empty() || (resourceManager && resourceManager->HasInflightUploads());
                if (hasActiveAsyncWork) {
                    (void)threads->Wakeup().WaitFor(std::chrono::milliseconds(500));
                } else {
                    (void)threads->Wakeup().Wait();
                }
                if (activeEncode) {
                    activeEncode->polledPending = false;
                }
            }
        }
        ShutdownCoordinator(exitedFatal);
    }

} // namespace sky::aurora
