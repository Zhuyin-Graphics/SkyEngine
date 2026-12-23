#include "FrameOrchestrator.h"

#include "graph/FrameGraphBuilder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>

namespace sky::aurora {

    // =========================================================================
    // RuntimeFrameOrchestrator (Live GPU Coordinator Runtime)
    // =========================================================================

    RuntimeFrameOrchestrator::RuntimeFrameOrchestrator(RendererInitInfo init, Instance &instance, std::shared_ptr<RuntimeEvents> events)
        : init(init), events(events), deviceSession(init, instance, std::move(events))
    {
    }

    void RuntimeFrameOrchestrator::SetWakeup(std::function<void()> wakeup)
    {
        wakeCoordinator = std::move(wakeup);
    }

    bool RuntimeFrameOrchestrator::HasInFlightWork() const
    {
        return !pending.empty() || !encoding.empty() || !submissions.empty() || !retirements.empty() ||
               deviceSession.HasClosingOutputs() || HasUploads() || retirementQueue.PendingCount() > 0;
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Initialize()
    {
        if (auto error = deviceSession.Initialize([this]() {
                {
                    std::lock_guard lock(backpressureMutex);
                    ++backpressureEpoch;
                }
                backpressureCv.notify_all();
                if (wakeCoordinator) {
                    wakeCoordinator();
                }
            })) {
            return error;
        }
        auto created = ResourceCatalog::Create({events->info.deviceEpoch, init.maxPendingResourceBytes});
        if (const auto *error = std::get_if<RendererError>(&created)) {
            return *error;
        }
        catalog = std::move(std::get<std::unique_ptr<ResourceCatalog>>(created));

        ResourceUploadLimits limits;
        limits.bytesPerFrame        = init.maxUploadBytesPerFrame;
        limits.inflightBytes        = init.maxUploadBytesPerFrame * init.inflightFrames;
        limits.pendingBatches       = init.inflightFrames;
        limits.pendingResourceBytes = init.maxPendingResourceBytes;
        auto uploaded               = ResourceUploader::Create(*deviceSession.GetDevice(), *deviceSession.GetContext(), *catalog, limits);
        if (const auto *error = std::get_if<FrameError>(&uploaded)) {
            return MapFrameError(*error);
        }
        uploader     = std::move(std::get<std::unique_ptr<ResourceUploader>>(uploaded));
        graphSession = std::make_unique<FrameGraphSession>(deviceSession, *catalog, *uploader, tickets);
        return {};
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Validate(const FramePacket &packet) const
    {
        if (auto error = features.Validate(packet)) {
            return error;
        }
        uint64_t   bytes    = 0;
        const auto validKey = [&](const RenderResourceKey &key) {
            return key.product && key.revision && key.deviceEpoch == events->info.deviceEpoch;
        };
        if (packet.releasedResources.size() > 4096 || !std::all_of(packet.releasedResources.begin(), packet.releasedResources.end(), validKey)) {
            return RendererError{RendererErrorCode::INVALID_PACKET, "Invalid released resource versions"};
        }
        for (const auto &payload : packet.extensions) {
            if (!std::all_of(payload.resources.begin(), payload.resources.end(), validKey)) {
                return RendererError{RendererErrorCode::INVALID_PACKET, "Invalid feature resource versions"};
            }
        }
        if (packet.commands.size() > 65536 || packet.readbacks.size() > 16) {
            return RendererError{RendererErrorCode::INVALID_PACKET, "Packet command budget exceeded"};
        }
        for (const auto &command : packet.commands) {
            const auto *ready = std::get_if<ResourceCpuReady>(&command);
            if (!ready) {
                continue;
            }
            const auto &payload = ready->payload;
            if (payload.resource.deviceEpoch != events->info.deviceEpoch || !payload.resource.product || !payload.resource.revision ||
                payload.format.Empty() || (!payload.material && payload.bytes.empty()) || payload.bytes.size() % 4 ||
                !IsValidRenderResourceMetadata(payload.metadata) || (payload.mesh && payload.material) ||
                (payload.metadata.image && (payload.mesh || payload.material))) {
                return RendererError{RendererErrorCode::INVALID_PACKET, "Invalid owned renderer resource payload"};
            }
            const auto payloadBytes = RenderResourceCpuBytes(payload);
            if (payloadBytes > init.maxPendingResourceBytes - bytes) {
                return RendererError{RendererErrorCode::OUT_OF_MEMORY, "Packet resource budget exceeded"};
            }
            bytes += payloadBytes;
            if (payload.metadata.image) {
                const auto &image = *payload.metadata.image;
                if (RenderImageByteSize(image) != payload.bytes.size() || image.arrayLayers > UINT16_MAX ||
                    uint64_t(image.mipLevels) * image.arrayLayers > 1024 || image.width > INT32_MAX / 4 || image.height > INT32_MAX) {
                    return RendererError{RendererErrorCode::INVALID_PACKET, "Image payload exceeds supported upload layout"};
                }
            }
            if (payload.mesh && (payload.mesh->streams.empty() || payload.mesh->attributes.empty() ||
                                 payload.mesh->lods.size() != payload.metadata.lodDistances.size() + 1)) {
                return RendererError{RendererErrorCode::INVALID_PACKET, "Mesh layout and LOD metadata disagree"};
            }
            if (payload.mesh) {
                const auto validRange = [&](uint64_t offset, uint64_t size) {
                    return size && offset <= payload.bytes.size() && size <= payload.bytes.size() - offset;
                };
                for (const auto &stream : payload.mesh->streams) {
                    if (!validRange(stream.offset, stream.size) || !stream.stride || stream.size < stream.stride) {
                        return RendererError{RendererErrorCode::INVALID_PACKET, "Mesh stream exceeds its owned bytes"};
                    }
                }
                for (const auto &lod : payload.mesh->lods) {
                    if (!validRange(lod.offset, lod.size)) {
                        return RendererError{RendererErrorCode::INVALID_PACKET, "Mesh LOD exceeds its owned bytes"};
                    }
                }
            }
            if (payload.material) {
                if (payload.material->techniques.empty()) {
                    return RendererError{RendererErrorCode::INVALID_PACKET, "Material requires explicit techniques"};
                }
                std::set<Name> tags;
                for (const auto &technique : payload.material->techniques) {
                    if (technique.tag.Empty() || !tags.insert(technique.tag).second) {
                        return RendererError{RendererErrorCode::INVALID_PACKET, "Material requires unique nonempty Tags"};
                    }
                    const auto validate = [&](const RenderTechniqueData &program) -> std::optional<RendererError> {
                        if (program.compute || program.backend != deviceSession.GetDevice()->GetAPI() || !program.vertex || !program.fragment) {
                            return RendererError{RendererErrorCode::INVALID_PACKET, "Material requires graphics code for the backend"};
                        }
                        if (const auto error = ValidateFrameShader(program)) {
                            return RendererError{RendererErrorCode::INVALID_PACKET, error->message};
                        }
                        std::string error;
                        if (!ValidateRenderMaterialParameters(program, technique.parameters, payload.resource.deviceEpoch, error)) {
                            return RendererError{RendererErrorCode::INVALID_PACKET, std::move(error)};
                        }
                        return {};
                    };
                    if (const auto error = validate(technique.program)) {
                        return error;
                    }
                    std::set<std::tuple<bool, uint16_t, std::map<Name, uint32_t>>> selections;
                    for (const auto &variant : technique.variants) {
                        if (RenderMaterialInterfaceFingerprint(variant.program, 2) != RenderMaterialInterfaceFingerprint(technique.program, 2)) {
                            return RendererError{RendererErrorCode::INVALID_PACKET,
                                                 "Material declaration changes across Pipeline or Vertex variants"};
                        }
                        std::map<Name, uint32_t> pipeline;
                        for (const auto &entry : variant.pipeline.entries) {
                            if (entry.key.Empty() || !pipeline.emplace(entry.key, entry.value).second) {
                                return RendererError{RendererErrorCode::INVALID_PACKET, "Material variant has duplicate or empty Pipeline keys"};
                            }
                        }
                        if (!selections.emplace(variant.skinned, variant.vertexMask, std::move(pipeline)).second) {
                            return RendererError{RendererErrorCode::INVALID_PACKET, "Material has duplicate variant selections"};
                        }
                        if (const auto error = validate(variant.program)) {
                            return error;
                        }
                    }
                }
            }
        }
        return {};
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Applied(CpuSceneStore &store, FramePacket &packet, const PacketApplyResult &applied)
    {
        const auto applyStart = RuntimeClock::now();
        ApplyPacketEffects(store, packet, applied);
        SynchronizeSceneResources(store, packet.sequence, applied.changedScenes);
        SupplyCpuResources(packet);
        FreezePrepareResources(store);
        for (const auto &key : packet.releasedResources) {
            catalog->Release(key);
        }
        RefreshResources(store);
        deviceSession.SnapshotOutputs(store, terminal);
        pendingCpuTelemetry         = {};
        pendingCpuTelemetry.applyMs = ElapsedMs(applyStart, RuntimeClock::now());
        return terminal;
    }

    CpuPrepareBuildResult RuntimeFrameOrchestrator::Build(const FrozenCpuFrame &frame)
    {
        pendingPrepareStart = RuntimeClock::now();
        for (const auto &input : frame.Views()) {
            const auto clip = input.view.desc.projection * input.view.desc.view;
            if (!std::all_of(std::begin(clip.v), std::end(clip.v), [](float value) { return std::isfinite(value); })) {
                const auto id = input.view.desc.scene;
                if (std::find(pausedScenes.begin(), pausedScenes.end(), id) == pausedScenes.end()) {
                    pausedScenes.push_back(id);
                    events->Push(ScenePrepareFailed{id, frame.Sequence(), {RendererErrorCode::INVALID_ARGUMENT, "View projection overflows"}});
                }
            }
        }
        std::vector<ViewportId> geometryOutputs, conservativeOutputs;
        for (const auto &payload : pendingExtensions) {
            if (payload.requireSceneGeometry) {
                geometryOutputs.insert(geometryOutputs.end(), payload.outputs.begin(), payload.outputs.end());
            }
            if (payload.conservativeRasterVisibility) {
                conservativeOutputs.insert(conservativeOutputs.end(), payload.outputs.begin(), payload.outputs.end());
            }
        }
        size_t rowsPerChunk = 1024;
        if (init.prepareWorkers > 1) {
            size_t maxSceneEntities = 0;
            for (const SceneId scene : frame.Scenes()) {
                maxSceneEntities = std::max(maxSceneEntities, frame.SceneEntityCount(scene));
            }
            const size_t targetChunks = size_t(init.prepareWorkers) * 2;
            const size_t adaptive     = (maxSceneEntities + targetChunks - 1) / targetChunks;
            rowsPerChunk              = std::clamp<size_t>(adaptive, 64, 512);
        }
        auto built = BuildPreparedSceneProgram(frame, prepareResources.cpu, rowsPerChunk, pausedScenes, geometryOutputs, conservativeOutputs);
        if (const auto *error = std::get_if<RendererError>(&built)) {
            return *error;
        }
        scenePreparation                     = std::move(std::get<PreparedSceneProgram>(built));
        scenePreparation->frame.extensions   = std::move(pendingExtensions);
        scenePreparation->frame.timeSeconds  = pendingTime;
        scenePreparation->frame.deltaSeconds = pendingDelta;
        return std::move(scenePreparation->work);
    }

    bool RuntimeFrameOrchestrator::RecoverPrepareFailure(const CpuPacketCompleted &result)
    {
        if (!scenePreparation || result.preparation.cancelled) {
            return false;
        }
        bool isolated = false;
        for (const auto &node : result.preparation.nodes) {
            if (node.state != PrepareNodeState::FAILED) {
                continue;
            }
            SceneId id;
            for (const auto &[system, scene] : scenePreparation->sceneSystems) {
                if (system == node.system) {
                    id = scene;
                }
            }
            for (const auto &[system, viewIndex] : scenePreparation->viewSystems) {
                if (system == node.system) {
                    id = scenePreparation->frame.views[viewIndex].view.scene;
                }
            }
            if (!id.IsValid()) {
                return false;
            }
            if (std::find(pausedScenes.begin(), pausedScenes.end(), id) == pausedScenes.end()) {
                pausedScenes.push_back(id);
            }
            events->Push(ScenePrepareFailed{id, result.application.sequence, {RendererErrorCode::INTERNAL_ERROR, node.diagnostic}});
            isolated = true;
        }
        return isolated;
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Prepared(CpuSceneStore &store, const CpuPacketCompleted &result)
    {
        if (!scenePreparation || !result.preparation.Succeeded()) {
            scenePreparation.reset();
            prepareResources = {};
            return {};
        }
        auto collected = CollectPreparedScene(*scenePreparation, result.preparation);
        scenePreparation.reset();
        if (const auto *error = std::get_if<RendererError>(&collected)) {
            return *error;
        }
        pendingCpuTelemetry.prepareMs             = ElapsedMs(pendingPrepareStart, RuntimeClock::now());
        pendingCpuTelemetry.prepareChunks         = result.preparation.parallelChunks;
        pendingCpuTelemetry.prepareSerialFallback = result.preparation.serialFallback;
        while (pending.size() >= init.maxPendingPackets) {
            uint64_t seen = 0;
            {
                std::lock_guard lock(backpressureMutex);
                seen = backpressureEpoch;
            }
            if (auto error = Pump(store)) {
                terminal = std::move(error);
                events->Push(RendererFailure{result.application.sequence, *terminal});
                prepareResources = {};
                return {};
            }
            if (pending.size() < init.maxPendingPackets || stopping) {
                break;
            }
            std::unique_lock lock(backpressureMutex);
            backpressureCv.wait_for(lock, std::chrono::milliseconds(1), [&] { return backpressureEpoch != seen || stopping; });
        }
        QueuePreparedFrame(std::move(std::get<std::shared_ptr<const PreparedFrame>>(collected)));
        if (auto error = Pump(store)) {
            terminal = std::move(error);
        }
        return {};
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Pump(CpuSceneStore &store)
    {
        if (!uploader || !deviceSession.GetScheduler()) {
            return {};
        }
        PollSubmissions();
        deviceSession.PumpOutputs(terminal);
        if (!terminal) {
            SubmitEncodedFrames();
        }
        RefreshResources(store);
        if (terminal) {
            return terminal;
        }
        if (auto error = StartPendingFrame()) {
            return error;
        }
        Retire(store);
        for (const auto id : features.CollectRetired()) {
            events->Push(RenderFeatureRetired{id});
        }
        return terminal;
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::Shutdown(CpuSceneStore &store)
    {
        stopping            = true;
        bool outputsClosing = false;
        auto *scheduler     = deviceSession.GetScheduler();
        auto *context       = deviceSession.GetContext();

        while (scheduler && !terminal) {
            if (!outputsClosing && pending.empty() && encoding.empty() && submissions.empty()) {
                scheduler->RequestShutdown();
                outputsClosing = true;
            }
            if (outputsClosing && scheduler->Empty()) {
                break;
            }
            uint64_t seen = 0;
            {
                std::lock_guard lock(backpressureMutex);
                seen = backpressureEpoch;
            }
            if (auto error = Pump(store)) {
                terminal = std::move(error);
                break;
            }
            if (outputsClosing && scheduler->Empty()) {
                break;
            }
            std::unique_lock lock(backpressureMutex);
            backpressureCv.wait_for(lock, std::chrono::milliseconds(1), [&] { return backpressureEpoch != seen; });
        }
        if (scheduler && !outputsClosing) {
            scheduler->RequestShutdown();
        }
        if (terminal) {
            events->failed = true;
            for (const auto &frame : pending) {
                if (frame.inputs.prepared->packetSequence) {
                    events->Push(RendererFailure{frame.inputs.prepared->packetSequence, *terminal});
                }
            }
            for (const auto &frame : encoding) {
                const auto cancelled = context->Cancel(frame.ticket);
                if (const auto *error = std::get_if<FrameError>(&cancelled)) {
                    RecordTerminal(*error);
                }
            }
            while (!encoding.empty()) {
                auto    &frame     = encoding.front();
                uint64_t seen      = 0;
                {
                    std::lock_guard lock(backpressureMutex);
                    seen = backpressureEpoch;
                }
                auto collected = context->TryCollect(frame.ticket);
                if (std::holds_alternative<FramePending>(collected)) {
                    std::unique_lock lock(backpressureMutex);
                    backpressureCv.wait_for(lock, std::chrono::milliseconds(1), [&] { return backpressureEpoch != seen; });
                    continue;
                }
                std::optional<RendererError> frameError;
                if (const auto *failed = std::get_if<EncodingFailed>(&collected)) {
                    frameError = MapFrameError(failed->error);
                    RecordTerminal(failed->error);
                } else if (const auto *error = std::get_if<FrameError>(&collected)) {
                    frameError = MapFrameError(*error);
                    RecordTerminal(*error);
                }
                if (auto *recording = std::get_if<std::unique_ptr<RecordedFrame>>(&collected)) {
                    recording->reset();
                }
                for (const auto &feature : frame.features) {
                    feature.lease->registration.feature->OnFrameDiscarded(frame.sequence);
                }
                if (frame.sequence) {
                    events->Push(RendererFailure{frame.sequence, frameError.value_or(*terminal)});
                }
                Abandon(frame);
                encoding.erase(encoding.begin());
            }
            for (const auto &[serial, frame] : submissions) {
                if (frame.sequence) {
                    events->Push(RendererFailure{frame.sequence, *terminal});
                }
            }
        }
        deviceSession.WaitIdle();
        (void)retirementQueue.FlushAll();
        pending.clear();
        encoding.clear();
        submissions.clear();
        prepareResources = {};
        scenePreparation.reset();
        deviceSession.ClearOutputs();
        materials.clear();
        meshes.clear();
        sceneGeometry.Clear();
        graphSession.reset();
        uploader.reset();
        if (catalog) {
            for (const auto &[key, ticket] : tickets) {
                const auto status = catalog->GetStatus(ticket);
                if (const auto *value = std::get_if<ResourceCatalogStatus>(&status);
                    value && value->state != RenderResourceState::RESIDENT && value->state != RenderResourceState::FAILED &&
                    value->state != RenderResourceState::CANCELLED) {
                    catalog->Fail(ticket, terminal.value_or(RendererError{RendererErrorCode::NOT_READY, "Renderer stopped before resource completion"}));
                }
            }
            PublishResources();
        }
        catalog.reset();
        // Destroy scheduler and DeviceFrameContext before retiring features so retained feature leases drop before VkDevice teardown.
        deviceSession.ShutdownContextAndScheduler();
        features.Shutdown();
        for (const auto id : features.CollectRetired()) {
            events->Push(RenderFeatureRetired{id});
        }
        deviceSession.ShutdownDevice();
        for (const auto &retired : retirements) {
            Acknowledge(store, retired.id);
        }
        retirements.clear();
        return terminal;
    }

    void RuntimeFrameOrchestrator::ApplyPacketEffects(CpuSceneStore &store, FramePacket &packet, const PacketApplyResult &applied)
    {
        features.Apply(packet);
        pendingExtensions  = std::move(packet.extensions);
        pendingTime        = packet.timeSeconds;
        pendingDelta       = packet.deltaSeconds;
        events->Push(PacketApplied{packet.sequence});
        requestedReadbacks = packet.readbacks;
        for (const auto changed : applied.changedScenes) {
            std::erase(pausedScenes, changed);
        }
        for (const auto &retired : applied.retirements) {
            retirements.push_back({retired, packet.sequence});
            if (const auto *id = std::get_if<ViewportId>(&retired)) {
                deviceSession.OnViewportRetired(*id, terminal);
            }
        }
        for (size_t index = 0; index < packet.commands.size(); ++index) {
            if (std::any_of(applied.skipped.begin(), applied.skipped.end(),
                            [&](const auto &skip) { return skip.source == CommandSource::PACKET && skip.commandIndex == index; })) {
                continue;
            }
            std::visit(
                [&](const auto &command) {
                    using T = std::decay_t<decltype(command)>;
                    if constexpr (std::is_same_v<T, CreateViewport> || std::is_same_v<T, ResizeViewport>) {
                        if (const auto *viewport = store.FindViewport(command.id)) {
                            deviceSession.UpdateOutput(*viewport, terminal);
                        }
                    } else if constexpr (std::is_same_v<T, CreateView> || std::is_same_v<T, UpdateView>) {
                        if (const auto *view = store.FindView(command.id)) {
                            std::erase(pausedScenes, view->desc.scene);
                        }
                    }
                },
                packet.commands[index]);
        }
    }

    void RuntimeFrameOrchestrator::SynchronizeSceneResources(CpuSceneStore &store, uint64_t sequence, std::span<const SceneId> changedScenes)
    {
        auto resourceScenes = store.SelectPrepareInputs().scenes;
        for (const auto id : changedScenes) {
            if (std::find(resourceScenes.begin(), resourceScenes.end(), id) == resourceScenes.end()) {
                resourceScenes.push_back(id);
            }
        }
        for (const auto id : resourceScenes) {
            store.ForEachMeshEntity(id, [&](RenderEntityId extId, const RenderMesh &mesh) {
                for (const auto slot : {ResourceBindingSlot::MESH, ResourceBindingSlot::MATERIAL}) {
                    const auto &binding = slot == ResourceBindingSlot::MESH ? mesh.mesh : mesh.material;
                    if (!binding.resource.product) {
                        continue;
                    }
                    const auto requested = catalog->Request(store, {{id, extId}, slot, binding.bindingRevision, sequence});
                    if (const auto *request = std::get_if<ResourceRequest>(&requested)) {
                        tickets[MakeResourceKey(request->ticket.resource)] = request->ticket;
                    } else {
                        events->Push(ResourceStateChanged{binding.resource, RenderResourceState::FAILED, 0, std::get<RendererError>(requested)});
                    }
                }
            });
        }
    }

    void RuntimeFrameOrchestrator::SupplyCpuResources(FramePacket &packet)
    {
        for (auto &command : packet.commands) {
            auto *ready = std::get_if<ResourceCpuReady>(&command);
            if (!ready) {
                continue;
            }
            auto      &payload   = ready->payload;
            const auto key       = payload.resource;
            const auto requested = catalog->Request(key, true);
            if (const auto *error = std::get_if<RendererError>(&requested)) {
                events->Push(ResourceStateChanged{key, RenderResourceState::FAILED, 0, *error});
                continue;
            }
            const auto request           = std::get<ResourceRequest>(requested);
            tickets[MakeResourceKey(key)] = request.ticket;
            if (!request.needsCpuData) {
                if (sceneGeometry.NeedsRetry(key)) {
                    sceneGeometry.Store(std::make_shared<const RenderResourcePayload>(std::move(payload)), init.maxPendingResourceBytes);
                }
                continue;
            }
            const bool material = payload.material.has_value();
            if (auto error = CacheRaster(payload)) {
                catalog->Fail(request.ticket, *error);
            } else if (auto error = catalog->Supply(request.ticket, payload)) {
                catalog->Fail(request.ticket, *error);
            } else {
                sceneGeometry.Store(catalog->BorrowPayload(request.ticket), init.maxPendingResourceBytes);
                if (material) {
                    if (auto error = catalog->AdoptResident(request.ticket, key, std::make_shared<const ResourceBacking>(ResourceBufferBacking{}))) {
                        catalog->Fail(request.ticket, *error);
                    }
                }
            }
        }
    }

    void RuntimeFrameOrchestrator::FreezePrepareResources(CpuSceneStore &store)
    {
        std::erase_if(pausedScenes, [&](SceneId id) { return !store.FindScene(id); });
        std::vector<RenderResourceKey> external;
        for (const auto &payload : pendingExtensions) {
            external.insert(external.end(), payload.resources.begin(), payload.resources.end());
        }
        prepareResources         = catalog->Freeze(store, true, external);
        const auto originalCount = external.size();
        for (const auto &pin : prepareResources.pins) {
            const auto material = materials.find(MakeResourceKey(pin->cpu->resource));
            if (material == materials.end()) {
                continue;
            }
            for (const auto &[tag, technique] : material->second.techniques) {
                for (const auto &image : technique.parameters.images) {
                    ShaderParameterHandle handle;
                    if (technique.shader->GetParameterTable().Resolve(image.name, 2, handle) == ShaderParameterLookup::READY &&
                        std::find(external.begin(), external.end(), image.resource) == external.end()) {
                        external.push_back(image.resource);
                    }
                }
            }
        }
        if (external.size() != originalCount) {
            prepareResources = catalog->Freeze(store, true, external);
        }
        externalDependencies = std::move(external);
    }

    void RuntimeFrameOrchestrator::QueuePreparedFrame(std::shared_ptr<const PreparedFrame> prepared)
    {
        PreparedRenderFrame frame;
        frame.inputs.prepared = std::move(prepared);
        frame.resources       = std::move(prepareResources);
        if (std::ranges::any_of(frame.inputs.prepared->extensions, [](const auto &payload) { return payload.requireSceneGeometry; })) {
            frame.inputs.sceneGeometry = sceneGeometry.Freeze(frame.resources);
        }
        frame.outputs         = deviceSession.TakeSnapshots();
        frame.readbacks       = std::move(requestedReadbacks);
        frame.outputVersions  = deviceSession.GetOutputs();
        frame.features        = features.Snapshot();
        frame.sceneExtensions = features.SnapshotExtensions();
        frame.cpuTelemetry    = pendingCpuTelemetry;
        pendingCpuTelemetry   = {};
        for (const auto &pin : frame.resources.pins) {
            const auto key = MakeResourceKey(pin->cpu->resource);
            if (const auto found = meshes.find(key); found != meshes.end()) {
                frame.meshes.push_back(found->second);
            }
            if (const auto found = materials.find(key); found != materials.end()) {
                frame.materials.push_back(found->second);
            }
        }
        pending.push_back(std::move(frame));
    }

    void RuntimeFrameOrchestrator::PollSubmissions()
    {
        std::array<FrameCompletion, 16> completions;
        const auto                      completed = uploader->PollCompleted(completions);
        deviceSession.GetScheduler()->OnCompleted(std::span(completions).first(completed));
        uint64_t maxCompletedSerial = 0;
        for (const auto &completion : std::span(completions).first(completed)) {
            maxCompletedSerial = std::max(maxCompletedSerial, completion.token.serial);
            const auto found   = submissions.find(completion.token.serial);
            if (completion.status != FrameCompletionStatus::COMPLETE) {
                terminal = MapFrameError(completion.error);
                if (found != submissions.end() && found->second.sequence) {
                    events->Push(RendererFailure{found->second.sequence, *terminal});
                }
            } else if (found != submissions.end() && found->second.sequence) {
                bool                              readbackFailed = false;
                std::vector<FrameImageStatistics> statistics;
                for (auto &entry : found->second.statistics) {
                    const auto *mapped = entry.buffer->Map();
                    if (!mapped) {
                        readbackFailed = true;
                        continue;
                    }
                    const auto *bytes = mapped;
                    for (uint64_t offset = 0; offset < entry.buffer->GetSize(); offset += 4) {
                        ++entry.statistics.bins[bytes[offset]];
                        for (size_t channel = 0; channel < 4; ++channel) {
                            entry.statistics.channelSums[channel] += bytes[offset + channel];
                        }
                    }
                    entry.buffer->UnMap();
                    statistics.push_back(std::move(entry.statistics));
                }
                for (const auto &readback : found->second.readbacks) {
                    const auto *mapped = readback.buffer->Map();
                    if (!mapped) {
                        readbackFailed = true;
                        continue;
                    }
                    ViewportReadback result{found->second.sequence, readback.viewport, readback.extent, readback.format, {}};
                    result.bytes.assign(mapped, mapped + readback.buffer->GetSize());
                    readback.buffer->UnMap();
                    events->Push(std::move(result));
                }
                if (readbackFailed) {
                    events->Push(RendererFailure{found->second.sequence, {RendererErrorCode::INTERNAL_ERROR, "Readback mapping failed"}});
                } else {
                    FrameGraphTelemetry telemetry   = completion.telemetry;
                    const auto         &cpu         = found->second.cpuTelemetry;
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
                    events->Push(FrameCompleted{found->second.sequence, completion.token.serial, completion.gpuProfile, std::move(statistics),
                                                telemetry});
                }
            }
            if (found != submissions.end()) {
                submissions.erase(found);
            }
        }
        if (maxCompletedSerial > 0) {
            (void)retirementQueue.Reclaim(maxCompletedSerial);
        }
    }

    void RuntimeFrameOrchestrator::SubmitEncodedFrames()
    {
        auto *context   = deviceSession.GetContext();
        auto *scheduler = deviceSession.GetScheduler();
        // Submit strictly in FIFO packetSequence order; never let frame N+1 overtake frame N.
        while (!encoding.empty()) {
            auto &front  = encoding.front();
            auto  result = context->TryCollect(front.ticket);
            if (std::holds_alternative<FramePending>(result)) {
                break;
            }
            if (auto *recording = std::get_if<std::unique_ptr<RecordedFrame>>(&result)) {
                const auto collectedTime        = RuntimeClock::now();
                front.cpuTelemetry.encodeWaitMs = ElapsedMs(front.dispatchTime, collectedTime);
                auto submitted                  = scheduler->Submit(*recording, front.upload ? uploader.get() : nullptr, front.upload);
                front.cpuTelemetry.submitMs     = ElapsedMs(collectedTime, RuntimeClock::now());
                if (const auto *accepted = std::get_if<SubmissionAccepted>(&submitted)) {
                    for (const auto &feature : front.features) {
                        feature.lease->registration.feature->OnFrameSubmitted(front.sequence);
                    }
                    submissions[accepted->token.serial] = {front.sequence, std::move(front.readbacks), std::move(front.statistics),
                                                           front.cpuTelemetry};
                    for (const auto &output : front.offscreen) {
                        output->initialized = true;
                    }
                } else if (const auto *uncertain = std::get_if<SubmissionIndeterminate>(&submitted)) {
                    for (const auto &feature : front.features) {
                        feature.lease->registration.feature->OnFrameDiscarded(front.sequence);
                    }
                    terminal = MapFrameError(uncertain->error);
                    events->Push(RendererFailure{front.sequence, *terminal});
                } else {
                    const auto error = std::get<SubmissionRejected>(submitted).error;
                    recording->reset();
                    Discard(front, error);
                }
            } else {
                const auto *failed = std::get_if<EncodingFailed>(&result);
                const auto *error  = std::get_if<FrameError>(&result);
                Discard(front, failed ? failed->error : error ? *error : FrameError{FrameErrorCode::ENCODE_FAILED});
            }
            encoding.erase(encoding.begin());
            if (terminal) {
                break;
            }
        }
    }

    void RuntimeFrameOrchestrator::RefreshResources(CpuSceneStore &store)
    {
        PublishResources();
        if (catalog->Prune(store, externalDependencies)) {
            PublishResources();
        }
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::StartPendingFrame()
    {
        if (encoding.empty()) {
            deviceSession.SyncRuntimeSwitches();
            if (!pending.empty()) {
                auto begun = deviceSession.GetContext()->TryBeginSlot();
                if (const auto *error = std::get_if<FrameError>(&begun)) {
                    return MapFrameError(*error);
                }
                if (const auto *lease = std::get_if<DeviceFrameLease>(&begun)) {
                    auto frame = std::move(pending.front());
                    pending.pop_front();
                    frame.inputs.lease = *lease;
                    graphSession->BuildAndDispatch(std::move(frame), encoding, terminal,
                                                   [this](const EncodingFrame &f, const FrameError &e) { Discard(f, e); });
                }
            } else if (!stopping && HasUploads()) {
                PreparedRenderFrame frame;
                frame.inputs.prepared = std::make_shared<const PreparedFrame>();
                pending.push_back(std::move(frame));
            }
        }
        return {};
    }

    std::optional<RendererError> RuntimeFrameOrchestrator::CacheRaster(const RenderResourcePayload &payload)
    {
        const auto key = MakeResourceKey(payload.resource);
        if (payload.mesh) {
            meshes[key] = {payload.resource, payload.mesh->streams, payload.mesh->attributes, payload.mesh->lods};
        }
        if (payload.material) {
            PreparedMaterialTechniques material;
            material.resource = payload.resource;
            const auto add    = [&](const RenderTechniqueData &source, const ShaderVariant &pipeline, bool skinned, bool pipelineAgnostic,
                                 uint16_t vertexMask, Name tag, const RenderMaterialParameters &parameters) -> std::optional<RendererError> {
                auto created = CreateFrameShader(*deviceSession.GetDevice(), source);
                if (const auto *error = std::get_if<FrameError>(&created)) {
                    return MapFrameError(*error);
                }
                PreparedMaterialLayout layout;
                layout.resource         = payload.resource;
                layout.shader           = std::move(std::get<ShaderPtr>(created));
                layout.pipeline         = pipeline;
                layout.skinned          = skinned;
                layout.pipelineAgnostic = pipelineAgnostic;
                layout.vertexMask       = vertexMask;
                layout.blend            = source.blend;
                layout.depth            = source.depth;
                layout.cullMode         = source.cullMode;
                layout.parameters       = parameters;
                material.techniques.emplace_back(tag, std::move(layout));
                return {};
            };
            for (const auto &technique : payload.material->techniques) {
                if (!technique.variants.empty()) {
                    for (const auto &variant : technique.variants) {
                        if (const auto error = add(variant.program, variant.pipeline, variant.skinned, false, variant.vertexMask, technique.tag,
                                                   technique.parameters)) {
                            return error;
                        }
                    }
                } else if (const auto error = add(technique.program, {}, false, true, 0, technique.tag, technique.parameters)) {
                    return error;
                }
            }
            materials[key] = std::move(material);
        }
        return {};
    }

    bool RuntimeFrameOrchestrator::HasUploads() const
    {
        if (!catalog) {
            return false;
        }
        for (const auto &[key, ticket] : tickets) {
            const auto status = catalog->GetStatus(ticket);
            if (const auto *current = std::get_if<ResourceCatalogStatus>(&status); current && current->state == RenderResourceState::CPU_READY) {
                return true;
            }
        }
        return false;
    }

    void RuntimeFrameOrchestrator::PublishResources()
    {
        for (auto it = tickets.begin(); it != tickets.end();) {
            const auto  status  = catalog->GetStatus(it->second);
            const auto *current = std::get_if<ResourceCatalogStatus>(&status);
            if (!current) {
                resourceStates.erase(it->first);
                materials.erase(it->first);
                meshes.erase(it->first);
                sceneGeometry.Erase(it->second.resource);
                it = tickets.erase(it);
                continue;
            }
            const auto found = resourceStates.find(it->first);
            if (found == resourceStates.end() || found->second != current->state) {
                events->Push(ResourceStateChanged{it->second.resource, current->state, current->submission.serial, current->error});
                resourceStates[it->first] = current->state;
            }
            if (current->state == RenderResourceState::FAILED || current->state == RenderResourceState::CANCELLED) {
                materials.erase(it->first);
                meshes.erase(it->first);
                sceneGeometry.Erase(it->second.resource);
            }
            ++it;
        }
    }

    void RuntimeFrameOrchestrator::Acknowledge(CpuSceneStore &store, const CpuRetirement &retired)
    {
        if (!store.AcknowledgeRetirement(retired)) {
            return;
        }
        std::visit(
            [&](auto id) {
                using T = decltype(id);
                if constexpr (std::is_same_v<T, SceneId>) {
                    for (const auto &feature : features.Snapshot(true)) {
                        feature.lease->registration.feature->OnSceneDestroyed(id);
                    }
                    events->Push(SceneDestroyed{id});
                } else if constexpr (std::is_same_v<T, RenderEntityRef>) {
                    events->Push(EntityDestroyed{id});
                } else if constexpr (std::is_same_v<T, ViewId>) {
                    for (const auto &feature : features.Snapshot(true)) {
                        feature.lease->registration.feature->OnViewDestroyed(id);
                    }
                    events->Push(ViewDestroyed{id});
                } else {
                    events->Push(ViewportDestroyed{id});
                }
            },
            retired);
    }

    void RuntimeFrameOrchestrator::Retire(CpuSceneStore &store)
    {
        for (auto it = retirements.begin(); it != retirements.end();) {
            const auto older = [&](uint64_t sequence) { return sequence && sequence < it->sequence; };
            if (std::any_of(pending.begin(), pending.end(), [&](const auto &frame) { return older(frame.inputs.prepared->packetSequence); }) ||
                std::any_of(encoding.begin(), encoding.end(), [&](const auto &frame) { return older(frame.sequence); }) ||
                std::any_of(submissions.begin(), submissions.end(), [&](const auto &frame) { return older(frame.second.sequence); })) {
                ++it;
                continue;
            }
            if (const auto *id = std::get_if<ViewportId>(&it->id)) {
                if (deviceSession.IsViewportClosing(*id)) {
                    ++it;
                    continue;
                }
                deviceSession.CompleteViewportClose(*id);
            }
            Acknowledge(store, it->id);
            it = retirements.erase(it);
        }
    }

    void RuntimeFrameOrchestrator::Discard(const EncodingFrame &frame, const FrameError &error)
    {
        for (const auto &feature : frame.features) {
            feature.lease->registration.feature->OnFrameDiscarded(frame.sequence);
        }
        if (frame.sequence) {
            events->Push(RendererFailure{frame.sequence, MapFrameError(error)});
        }
        Abandon(frame);
        if (error.code == FrameErrorCode::DEVICE_LOST || error.cause.code == GpuErrorCode::DEVICE_LOST) {
            terminal = MapFrameError(error);
        }
    }

    void RuntimeFrameOrchestrator::Abandon(const EncodingFrame &frame)
    {
        deviceSession.GetScheduler()->Abandon(frame.lease);
        if (frame.upload) {
            const auto discarded = uploader->Discard(frame.upload);
            if (const auto *failure = std::get_if<FrameError>(&discarded)) {
                RecordTerminal(*failure);
            }
        }
        const auto discarded = deviceSession.GetContext()->DiscardUnsubmitted(frame.lease);
        if (const auto *failure = std::get_if<FrameError>(&discarded)) {
            RecordTerminal(*failure);
        }
    }

    void RuntimeFrameOrchestrator::RecordTerminal(const FrameError &error)
    {
        auto failure = MapFrameError(error);
        if (!terminal || (terminal->code != RendererErrorCode::DEVICE_LOST && failure.code == RendererErrorCode::DEVICE_LOST)) {
            terminal = std::move(failure);
        }
    }

    // =========================================================================
    // BackendFrameOrchestrator (Event-Driven IRenderBackend / Mock Reactor)
    // =========================================================================

    BackendFrameOrchestrator::BackendFrameOrchestrator(IRenderBackend &backend, const BackendOrchestratorInit &init)
        : backend(backend), init(init), frameSlotBusy(std::max<uint32_t>(1u, init.inflightFrames), false)
    {
    }

    std::variant<RendererError, std::unique_ptr<BackendFrameOrchestrator>>
    BackendFrameOrchestrator::Create(IRenderBackend &backend, const BackendOrchestratorInit &init)
    {
        if (init.inflightFrames == 0u || init.maxInflightEncodes == 0u || init.maxPendingPackets == 0u || init.frameWorkers == 0u ||
            init.backgroundWorkers == 0u) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "BackendFrameOrchestrator capacities and workers must be nonzero"};
        }
        auto orchestrator = std::unique_ptr<BackendFrameOrchestrator>(new BackendFrameOrchestrator(backend, init));
        if (auto error = orchestrator->Start()) {
            return *error;
        }
        return orchestrator;
    }

    BackendFrameOrchestrator::~BackendFrameOrchestrator()
    {
        RequestShutdown();
        Join();
    }

    std::optional<RendererError> BackendFrameOrchestrator::Start()
    {
        if (!packetQueue.Init(init.maxPendingPackets)) {
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid orchestrator packet queue capacity"};
        }
        auto createdThreads = RenderThreadSystem::Create({.frameWorkers = init.frameWorkers, .backgroundWorkers = init.backgroundWorkers});
        if (const auto *error = std::get_if<RendererError>(&createdThreads)) {
            return *error;
        }
        threads = std::move(std::get<std::unique_ptr<RenderThreadSystem>>(createdThreads));

        ScenePrepareInit prepInit;
        prepInit.workers      = init.frameWorkers;
        prepInit.externalPool = &threads->FramePool();
        auto prepCreated      = ScenePrepareScheduler::Create(prepInit);
        if (!prepCreated.scheduler) {
            return prepCreated.error.value_or(RendererError{RendererErrorCode::INTERNAL_ERROR, "Failed to initialize prepare scheduler"});
        }
        prepareScheduler = std::move(prepCreated.scheduler);

        coordinatorThread = std::thread([this]() { RunLoop(); });
        {
            std::unique_lock lock(startMutex);
            startCv.wait(lock, [this] { return started; });
        }
        if (startError) {
            Join();
            return startError;
        }
        return {};
    }

    PacketSubmitResult BackendFrameOrchestrator::TrySubmit(std::unique_ptr<FramePacket> &packet)
    {
        const auto cur = state.load(std::memory_order_acquire);
        if (cur != OrchestratorState::RUNNING) {
            return {PacketSubmitStatus::REJECTED, {RendererErrorCode::NOT_READY, "BackendFrameOrchestrator is not running"}};
        }
        auto result = packetQueue.TrySubmit(packet);
        if (result.status == PacketSubmitStatus::ACCEPTED) {
            threads->Wakeup().Wake(CoordinatorWakeBit::PACKET_ARRIVED);
        }
        return result;
    }

    size_t BackendFrameOrchestrator::PollEvents(std::span<RendererEvent> destination)
    {
        if (destination.empty()) {
            return 0u;
        }
        std::lock_guard lock(eventMutex);
        size_t          count = 0;
        while (count < destination.size() && !eventQueue.empty()) {
            destination[count++] = std::move(eventQueue.front());
            eventQueue.pop_front();
        }
        return count;
    }

    OrchestratorState BackendFrameOrchestrator::GetState() const noexcept
    {
        return state.load(std::memory_order_acquire);
    }

    bool BackendFrameOrchestrator::RequestCancelPrepare()
    {
        std::lock_guard lock(prepareCancelMutex);
        if (!activePrepareToken || activePrepareToken->Poll().result.state != CompletionState::PENDING) {
            return false;
        }
        activePrepareToken->RequestCancel();
        return true;
    }

    void BackendFrameOrchestrator::RequestShutdown()
    {
        shutdownRequested.store(true, std::memory_order_release);
        packetQueue.Close();
        if (threads) {
            threads->Wakeup().Wake(CoordinatorWakeBit::SHUTDOWN);
        }
    }

    void BackendFrameOrchestrator::Join()
    {
        if (coordinatorThread.joinable()) {
            coordinatorThread.join();
        }
    }

    BackendOrchestratorTelemetry BackendFrameOrchestrator::GetTelemetry() const noexcept
    {
        return BackendOrchestratorTelemetry{
            submittedFrameCount.load(std::memory_order_acquire),
            completedFrameCount.load(std::memory_order_acquire),
            overlappedPrepareCount.load(std::memory_order_acquire),
            threads ? threads->Wakeup().WakeCount() : 0u,
            retirementQueue.TotalReclaimed(),
        };
    }

    RenderThreadSystem *BackendFrameOrchestrator::GetThreadSystem() noexcept
    {
        return threads.get();
    }

    void BackendFrameOrchestrator::PushEvent(RendererEvent event)
    {
        std::lock_guard lock(eventMutex);
        eventQueue.push_back(std::move(event));
    }

    void BackendFrameOrchestrator::TransitionDeviceLost(uint64_t sequence, const RendererError &error)
    {
        if (!terminalError) {
            terminalError = error;
        }
        if (resourceManager) {
            resourceManager->OnDeviceLost();
        }
        state.store(OrchestratorState::DEVICE_LOST, std::memory_order_release);
        PushEvent(RendererFailure{sequence, error});
    }

    bool BackendFrameOrchestrator::HasOlderInflightFrames(uint64_t sequence) const noexcept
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
        for (const auto &enc : encodingQueue) {
            if (older(enc->sequence)) {
                return true;
            }
        }
        for (const auto &gpu : inflightGpu) {
            if (older(gpu.sequence)) {
                return true;
            }
        }
        return false;
    }

    void BackendFrameOrchestrator::ProcessPendingRetirements(uint64_t completedSerial)
    {
        for (auto it = pendingSurfaceResizes.begin(); it != pendingSurfaceResizes.end();) {
            if (HasOlderInflightFrames(it->sequence)) {
                ++it;
                continue;
            }
            if (const auto surfIt = nativeSurfaces.find(it->id.index);
                surfIt != nativeSurfaces.end() && surfIt->second.id == it->id && surfIt->second.surface == it->surface &&
                it->surface.IsValid() && it->extent.width > 0 && it->extent.height > 0) {
                const auto resized = backend.ResizeSurface(it->surface, it->extent.width, it->extent.height);
                if (const auto *err = std::get_if<FrameError>(&resized); err && err->code == FrameErrorCode::DEVICE_LOST) {
                    TransitionDeviceLost(it->sequence, MapFrameError(*err));
                }
            }
            it = pendingSurfaceResizes.erase(it);
        }

        bool enqueuedAny = false;
        for (auto it = pendingRetirements.begin(); it != pendingRetirements.end();) {
            if (HasOlderInflightFrames(it->sequence)) {
                ++it;
                continue;
            }
            IRenderBackend *raw = &backend;
            if (it->image.IsValid()) {
                const ImageHandle img = it->image;
                retirementQueue.Enqueue(completedSerial, [raw, img]() { (void)raw->DestroyImage(img); });
                enqueuedAny = true;
            }
            if (it->surface.IsValid()) {
                const SurfaceHandle surf = it->surface;
                retirementQueue.Enqueue(completedSerial, [raw, surf]() { (void)raw->DestroySurface(surf); });
                enqueuedAny = true;
            }
            if (it->id) {
                if (const auto *vp = std::get_if<ViewportId>(&*it->id)) {
                    (void)sceneStore.AcknowledgeRetirement(*vp);
                    PushEvent(ViewportDestroyed{*vp});
                } else if (const auto *sceneId = std::get_if<SceneId>(&*it->id)) {
                    (void)sceneStore.AcknowledgeRetirement(*sceneId);
                    PushEvent(SceneDestroyed{*sceneId});
                } else if (const auto *entityId = std::get_if<RenderEntityRef>(&*it->id)) {
                    (void)sceneStore.AcknowledgeRetirement(*entityId);
                    PushEvent(EntityDestroyed{*entityId});
                } else if (const auto *viewId = std::get_if<ViewId>(&*it->id)) {
                    (void)sceneStore.AcknowledgeRetirement(*viewId);
                    PushEvent(ViewDestroyed{*viewId});
                }
            }
            it = pendingRetirements.erase(it);
        }
        if (enqueuedAny) {
            const uint32_t reclaimed = retirementQueue.Reclaim(completedSerial);
            if (reclaimed > 0u) {
                retiredCount.fetch_add(reclaimed, std::memory_order_release);
            }
        }
    }

    void BackendFrameOrchestrator::ApplyViewportCommands(const FramePacket &packet, const PacketApplyResult &applied)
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
                    if constexpr (std::is_same_v<T, CreateViewport>) {
                        if (cmd.desc.kind == ViewportKind::OFFSCREEN) {
                            ImageHandle img;
                            if (cmd.desc.extent.width > 0 && cmd.desc.extent.height > 0) {
                                BackendImageDesc desc;
                                desc.imageType = ImageType::IMAGE_2D;
                                desc.format    = cmd.desc.format;
                                desc.extent    = {cmd.desc.extent.width, cmd.desc.extent.height, 1u};
                                desc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
                                auto created   = backend.CreateImage(desc);
                                if (const auto *h = std::get_if<ImageHandle>(&created)) {
                                    img = *h;
                                } else if (const auto *err = std::get_if<FrameError>(&created); err && err->code == FrameErrorCode::DEVICE_LOST) {
                                    TransitionDeviceLost(packet.sequence, MapFrameError(*err));
                                }
                            }
                            offscreenTargets[cmd.id.index] = {cmd.id, cmd.desc.extent, cmd.desc.format, img, 0};
                        } else if (cmd.desc.kind == ViewportKind::NATIVE_WINDOW) {
                            SurfaceHandle surf;
                            if (cmd.desc.extent.width > 0 && cmd.desc.extent.height > 0) {
                                BackendSurfaceDesc sdesc;
                                sdesc.windowHandle    = reinterpret_cast<void *>(cmd.desc.nativeWindow);
                                sdesc.width           = cmd.desc.extent.width;
                                sdesc.height          = cmd.desc.extent.height;
                                sdesc.preferredFormat = cmd.desc.format;
                                auto created          = backend.CreateSurface(sdesc);
                                if (const auto *h = std::get_if<SurfaceHandle>(&created)) {
                                    surf = *h;
                                } else if (const auto *err = std::get_if<FrameError>(&created); err && err->code == FrameErrorCode::DEVICE_LOST) {
                                    TransitionDeviceLost(packet.sequence, MapFrameError(*err));
                                }
                            }
                            nativeSurfaces[cmd.id.index] = {cmd.id, cmd.desc.extent, cmd.desc.nativeWindow, cmd.desc.format, surf, 0};
                        }
                    } else if constexpr (std::is_same_v<T, ResizeViewport>) {
                        if (const auto it = offscreenTargets.find(cmd.id.index); it != offscreenTargets.end() && it->second.id == cmd.id) {
                            if (it->second.image.IsValid()) {
                                PendingRetirement item;
                                item.sequence = packet.sequence;
                                item.image    = it->second.image;
                                pendingRetirements.push_back(std::move(item));
                            }
                            it->second.image  = {};
                            it->second.extent = cmd.extent;
                            if (cmd.extent.width > 0 && cmd.extent.height > 0) {
                                BackendImageDesc desc;
                                desc.imageType = ImageType::IMAGE_2D;
                                desc.format    = it->second.format;
                                desc.extent    = {cmd.extent.width, cmd.extent.height, 1u};
                                desc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
                                auto created   = backend.CreateImage(desc);
                                if (const auto *img = std::get_if<ImageHandle>(&created)) {
                                    it->second.image = *img;
                                } else if (const auto *err = std::get_if<FrameError>(&created); err && err->code == FrameErrorCode::DEVICE_LOST) {
                                    TransitionDeviceLost(packet.sequence, MapFrameError(*err));
                                }
                            }
                        } else if (const auto itN = nativeSurfaces.find(cmd.id.index); itN != nativeSurfaces.end() && itN->second.id == cmd.id) {
                            itN->second.extent = cmd.extent;
                            if (cmd.extent.width > 0 && cmd.extent.height > 0) {
                                if (itN->second.surface.IsValid()) {
                                    pendingSurfaceResizes.push_back(
                                        PendingSurfaceResize{packet.sequence, cmd.id, itN->second.surface, cmd.extent});
                                } else {
                                    BackendSurfaceDesc sdesc;
                                    sdesc.windowHandle    = reinterpret_cast<void *>(itN->second.nativeWindow);
                                    sdesc.width           = cmd.extent.width;
                                    sdesc.height          = cmd.extent.height;
                                    sdesc.preferredFormat = itN->second.format;
                                    auto created          = backend.CreateSurface(sdesc);
                                    if (const auto *h = std::get_if<SurfaceHandle>(&created)) {
                                        itN->second.surface = *h;
                                    } else if (const auto *err = std::get_if<FrameError>(&created);
                                               err && err->code == FrameErrorCode::DEVICE_LOST) {
                                        TransitionDeviceLost(packet.sequence, MapFrameError(*err));
                                    }
                                }
                            }
                        }
                    } else if constexpr (std::is_same_v<T, DestroyViewport>) {
                        PendingRetirement item;
                        item.sequence = packet.sequence;
                        item.id       = cmd.id;
                        if (const auto it = offscreenTargets.find(cmd.id.index); it != offscreenTargets.end() && it->second.id == cmd.id) {
                            item.image = it->second.image;
                            offscreenTargets.erase(it);
                        }
                        if (const auto it = nativeSurfaces.find(cmd.id.index); it != nativeSurfaces.end() && it->second.id == cmd.id) {
                            item.surface = it->second.surface;
                            nativeSurfaces.erase(it);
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
                if (const auto it = offscreenTargets.find(vp->index); it != offscreenTargets.end() && it->second.id == *vp) {
                    item.image = it->second.image;
                    offscreenTargets.erase(it);
                }
                if (const auto it = nativeSurfaces.find(vp->index); it != nativeSurfaces.end() && it->second.id == *vp) {
                    item.surface = it->second.surface;
                    nativeSurfaces.erase(it);
                }
            }
            pendingRetirements.push_back(std::move(item));
        }
        ProcessPendingRetirements(backend.PollCompletedSerial());
    }

    void BackendFrameOrchestrator::DrainAsyncAndGpuCompletions()
    {
        // Poll completed serial before consuming readbacks and buffer unmatched completions across ticks.
        const uint64_t completedSerial    = backend.PollCompletedSerial();
        auto           completedReadbacks = backend.ConsumeCompletedReadbacks();
        for (auto &rb : completedReadbacks) {
            bufferedReadbacks[rb.requestId] = std::move(rb);
        }
        if (!activePrepare && resourceManager && !resourceManager->IsDeviceLost()) {
            const auto res = resourceManager->BeginFrameBoundary(lastSubmittedSerial, completedSerial);
            if (const auto *err = std::get_if<FrameError>(&res); err && err->code == FrameErrorCode::DEVICE_LOST) {
                TransitionDeviceLost(0, MapFrameError(*err));
            }
        }
        // Reclaim retired GPU resources before announcing FrameCompleted so callers observe deterministic cleanup.
        const uint32_t reclaimed = retirementQueue.Reclaim(completedSerial);
        if (reclaimed > 0u) {
            retiredCount.fetch_add(reclaimed, std::memory_order_release);
        }
        while (!inflightGpu.empty() && inflightGpu.front().serial <= completedSerial) {
            auto frame = std::move(inflightGpu.front());
            inflightGpu.pop_front();
            frameSlotBusy[frame.slot] = false;
            for (const auto &[reqId, vpId] : frame.readbackViewports) {
                if (const auto rbIt = bufferedReadbacks.find(reqId); rbIt != bufferedReadbacks.end()) {
                    const auto &rb   = rbIt->second;
                    const auto &meta = frame.readbackMeta[reqId];
                    if (rb.succeeded) {
                        PushEvent(ViewportReadback{frame.sequence, vpId, meta.first, meta.second, rb.payload});
                    } else {
                        PushEvent(RendererFailure{frame.sequence, MapFrameError(rb.error)});
                    }
                    bufferedReadbacks.erase(rbIt);
                }
            }
            completedFrameCount.fetch_add(1u, std::memory_order_release);
            PushEvent(FrameCompleted{frame.sequence, frame.serial, {}, {}, {}});
        }
        ProcessPendingRetirements(completedSerial);
    }

    void BackendFrameOrchestrator::FinalizeCompletedPrepare()
    {
        if (!activePrepare || !activePrepare->done->load(std::memory_order_acquire)) {
            return;
        }
        auto prep = std::move(activePrepare);
        {
            std::lock_guard lock(prepareCancelMutex);
            activePrepareToken.reset();
        }
        const auto &result = prep->group->Wait();
        prep->frozen.reset();
        sceneStore.WaitUntilUnfrozen();
        if (resourceManager) {
            resourceManager->EndPrepareReadScope();
        }
        if (result.cancelled) {
            PushEvent(RendererFailure{prep->sequence, {RendererErrorCode::INTERNAL_ERROR, "Prepare cancelled"}});
            return;
        }
        if (!result.Succeeded()) {
            PushEvent(RendererFailure{prep->sequence, {RendererErrorCode::INTERNAL_ERROR, result.error}});
            return;
        }
        auto collected = CollectPreparedScene(prep->program, result);
        if (const auto *err = std::get_if<RendererError>(&collected)) {
            PushEvent(RendererFailure{prep->sequence, *err});
            return;
        }
        readyPrepared.push_back(PreparedWork{prep->sequence, std::move(std::get<std::shared_ptr<const PreparedFrame>>(collected)),
                                             std::move(prep->readbackTargets)});
    }

    void BackendFrameOrchestrator::TrySubmitReadyEncodes()
    {
        // Enforce strict ascending packetSequence GPU submission order.
        while (!encodingQueue.empty() && encodingQueue.front()->done.load(std::memory_order_acquire)) {
            auto work = std::move(encodingQueue.front());
            encodingQueue.pop_front();
            if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
                frameSlotBusy[work->slot] = false;
                if (terminalError) {
                    PushEvent(RendererFailure{work->sequence, *terminalError});
                }
                continue;
            }
            if (work->encodeError) {
                frameSlotBusy[work->slot] = false;
                PushEvent(RendererFailure{work->sequence, MapFrameError(*work->encodeError)});
                continue;
            }
            auto submitted = backend.ExecuteFrame(work->graph, work->readbackRequests);
            if (const auto *err = std::get_if<FrameError>(&submitted)) {
                frameSlotBusy[work->slot] = false;
                if (err->code == FrameErrorCode::DEVICE_LOST) {
                    TransitionDeviceLost(work->sequence, MapFrameError(*err));
                } else {
                    PushEvent(RendererFailure{work->sequence, MapFrameError(*err)});
                }
                continue;
            }
            const uint64_t serial = std::get<uint64_t>(submitted);
            lastSubmittedSerial   = serial;
            submittedFrameCount.fetch_add(1u, std::memory_order_release);
            for (const auto &[reqId, vpId] : work->readbackViewports) {
                if (const auto it = offscreenTargets.find(vpId.index); it != offscreenTargets.end() && it->second.id == vpId) {
                    it->second.lastSubmittedSerial = serial;
                }
            }
            inflightGpu.push_back(
                InflightGpuFrame{work->sequence, serial, work->slot, std::move(work->readbackViewports), std::move(work->readbackMeta)});
        }
    }

    void BackendFrameOrchestrator::TryComposeAndDispatchEncode()
    {
        while (state.load(std::memory_order_acquire) == OrchestratorState::RUNNING && !readyPrepared.empty() &&
               encodingQueue.size() < init.maxInflightEncodes) {
            uint32_t freeSlot = UINT32_MAX;
            for (uint32_t i = 0; i < static_cast<uint32_t>(frameSlotBusy.size()); ++i) {
                if (!frameSlotBusy[i]) {
                    freeSlot = i;
                    break;
                }
            }
            if (freeSlot == UINT32_MAX) {
                break;
            }

            auto work = std::move(readyPrepared.front());
            readyPrepared.pop_front();

            // Build FrozenFrameGraph; minimized 0x0 native windows are skipped without blocking offscreen views/readbacks.
            FrameGraphBuilder builder;
            auto              enc = std::make_shared<EncodingSlotWork>();
            enc->sequence         = work.sequence;
            enc->slot             = freeSlot;
            for (const auto &target : work.readbackTargets) {
                if (target.image.IsValid() && target.extent.width > 0 && target.extent.height > 0) {
                    const uint64_t  reqId = nextReadbackId++;
                    ReadbackRequest req;
                    req.requestId              = reqId;
                    req.kind                   = ReadbackKind::IMAGE;
                    req.image                  = target.image;
                    req.extent                 = {target.extent.width, target.extent.height, 1u};
                    req.subRange               = {0, 1, 0, 1, AspectFlagBit::COLOR_BIT};
                    enc->readbackRequests.push_back(req);
                    enc->readbackViewports[reqId] = target.viewport;
                    enc->readbackMeta[reqId]      = {target.extent, target.format};
                }
            }
            auto frozen = builder.Freeze();
            if (const auto *err = std::get_if<FrameError>(&frozen)) {
                PushEvent(RendererFailure{work.sequence, MapFrameError(*err)});
                continue;
            }
            enc->graph              = std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen));
            frameSlotBusy[freeSlot] = true;
            encodingQueue.push_back(enc);

            // Dispatch async encoding onto RenderFramePool (overlapping with Prepare(N+1)!).
            struct EncodeTaskBox {
                BackendFrameOrchestrator         *owner = nullptr;
                std::shared_ptr<EncodingSlotWork> slotWork;
            };
            auto *box     = new EncodeTaskBox{this, enc};
            threads->FramePool().Schedule([box](ThreadContext &) {
                if (box->owner->init.onEncodeTask) {
                    box->owner->init.onEncodeTask(box->slotWork->sequence, box->slotWork->slot);
                }
                box->slotWork->done.store(true, std::memory_order_release);
                box->owner->threads->Wakeup().Wake(CoordinatorWakeBit::ENCODE_DONE);
                delete box;
            });
        }
    }

    void BackendFrameOrchestrator::TryApplyAndDispatchPrepare()
    {
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING || activePrepare ||
            readyPrepared.size() >= init.maxPendingPackets) {
            return;
        }
        auto packet = packetQueue.TryPop();
        if (!packet) {
            return;
        }
        const uint64_t seq = packet->sequence;
        auto           applied = sceneStore.Apply(*packet, nullptr, false);
        if (!applied.Succeeded()) {
            PushEvent(RendererFailure{seq, applied.error.value_or(RendererError{RendererErrorCode::INVALID_PACKET, "Packet apply failed"})});
            return;
        }
        PushEvent(PacketApplied{seq});
        ApplyViewportCommands(*packet, applied);
        if (state.load(std::memory_order_acquire) != OrchestratorState::RUNNING) {
            return;
        }

        // Track when Prepare(N+1) starts while Encode(N) is actively running!
        if (!encodingQueue.empty()) {
            overlappedPrepareCount.fetch_add(1u, std::memory_order_relaxed);
        }

        const uint32_t parity = nextPrepareParity;
        nextPrepareParity ^= 1u;
        threads->ResetPrepareArena(parity);

        auto frozen = sceneStore.Freeze();
        if (!frozen) {
            PushEvent(RendererFailure{seq, {RendererErrorCode::NOT_READY, "Scene store failed to freeze"}});
            return;
        }
        auto emptyResources = std::make_shared<const std::vector<ResolvedResourceBinding>>();
        auto built          = BuildPreparedSceneProgram(*frozen, emptyResources, 64u);
        if (const auto *err = std::get_if<RendererError>(&built)) {
            frozen.reset();
            sceneStore.WaitUntilUnfrozen();
            PushEvent(RendererFailure{seq, *err});
            return;
        }

        auto prep      = std::make_unique<ActivePrepare>();
        prep->sequence = seq;
        prep->parity   = parity;
        prep->frozen   = std::move(frozen);
        prep->program  = std::move(std::get<PreparedSceneProgram>(built));
        for (const auto vpId : packet->readbacks) {
            if (const auto it = offscreenTargets.find(vpId.index);
                it != offscreenTargets.end() && it->second.id == vpId && it->second.image.IsValid() && it->second.extent.width > 0 &&
                it->second.extent.height > 0) {
                prep->readbackTargets.push_back(ReadbackTargetSnapshot{vpId, it->second.image, it->second.extent, it->second.format});
            }
        }

        auto kernel = std::move(prep->program.work.kernel);
        if (init.onPrepareTask) {
            auto hook = init.onPrepareTask;
            kernel    = [orig = std::move(kernel), hook = std::move(hook), seq, parity](const FrozenPrepareContext &ctx) {
                hook(seq, parity);
                if (orig) {
                    orig(ctx);
                }
            };
        }

        if (resourceManager) {
            resourceManager->BeginPrepareReadScope();
        }
        auto               doneFlag = prep->done;
        CoordinatorWakeup *wakeup   = &threads->Wakeup();
        auto               submitted = prepareScheduler->Submit(
            *prep->frozen, prep->program.work.systems, std::move(kernel), prep->program.work.partitions, prep->program.work.outputs,
            [doneFlag = std::move(doneFlag), wakeup]() {
                doneFlag->store(true, std::memory_order_release);
                wakeup->Wake(CoordinatorWakeBit::PREPARE_DONE);
            });
        if (!submitted.Accepted()) {
            prep->frozen.reset();
            sceneStore.WaitUntilUnfrozen();
            if (resourceManager) {
                resourceManager->EndPrepareReadScope();
            }
            PushEvent(RendererFailure{seq, submitted.error.value_or(RendererError{RendererErrorCode::INTERNAL_ERROR, "Prepare submit failed"})});
            return;
        }

        prep->group = std::move(submitted.group);
        {
            std::lock_guard lock(prepareCancelMutex);
            activePrepareToken = prep->group->GetCompletion();
        }
        activePrepare = std::move(prep);
    }

    void BackendFrameOrchestrator::ShutdownCoordinator()
    {
        state.store(OrchestratorState::DRAINING, std::memory_order_release);
        // Drain any active Prepare / Encode tasks first.
        while (activePrepare || !encodingQueue.empty()) {
            FinalizeCompletedPrepare();
            for (auto it = encodingQueue.begin(); it != encodingQueue.end();) {
                if ((*it)->done.load(std::memory_order_acquire)) {
                    frameSlotBusy[(*it)->slot] = false;
                    it                         = encodingQueue.erase(it);
                } else {
                    ++it;
                }
            }
            if (activePrepare || !encodingQueue.empty()) {
                (void)threads->Wakeup().Wait();
            }
        }
        readyPrepared.clear();
        backend.WaitIdle();
        DrainAsyncAndGpuCompletions();
        inflightGpu.clear();
        bufferedReadbacks.clear();
        pendingSurfaceResizes.clear();
        ProcessPendingRetirements(backend.PollCompletedSerial());

        for (const auto &[idx, target] : offscreenTargets) {
            if (target.image.IsValid()) {
                (void)backend.DestroyImage(target.image);
            }
        }
        offscreenTargets.clear();
        for (const auto &[idx, target] : nativeSurfaces) {
            if (target.surface.IsValid()) {
                (void)backend.DestroySurface(target.surface);
            }
        }
        nativeSurfaces.clear();
        backend.SetWakeupCallback({});

        if (resourceManager) {
            resourceManager->Shutdown();
            resourceManager.reset();
        }
        const uint32_t flushed = retirementQueue.FlushAll();
        retiredCount.fetch_add(flushed, std::memory_order_relaxed);
        prepareScheduler.reset();
        threads->Shutdown();
        state.store(OrchestratorState::STOPPED, std::memory_order_release);
        PushEvent(RendererStopped{});
    }

    void BackendFrameOrchestrator::RunLoop()
    {
        auto mgrCreated = RenderResourceManager::Create(backend, *threads, retirementQueue, init.resourceBudget);
        if (const auto *err = std::get_if<FrameError>(&mgrCreated)) {
            {
                std::lock_guard lock(startMutex);
                startError = MapFrameError(*err);
                started    = true;
            }
            state.store(OrchestratorState::FAILED, std::memory_order_release);
            startCv.notify_one();
            return;
        }
        resourceManager = std::move(std::get<std::unique_ptr<RenderResourceManager>>(mgrCreated));
        backend.SetWakeupCallback([this]() { threads->Wakeup().Wake(CoordinatorWakeBit::GPU_COMPLETED); });
        state.store(OrchestratorState::RUNNING, std::memory_order_release);
        {
            std::lock_guard lock(startMutex);
            started = true;
        }
        startCv.notify_one();

        for (;;) {
            FinalizeCompletedPrepare();
            DrainAsyncAndGpuCompletions();
            TrySubmitReadyEncodes();
            TryComposeAndDispatchEncode();
            TryApplyAndDispatchPrepare();

            if (shutdownRequested.load(std::memory_order_acquire)) {
                break;
            }

            // Re-check once more in case non-blocking work completed during this pass; otherwise sleep with 0 idle wakeups!
            const bool running          = (state.load(std::memory_order_acquire) == OrchestratorState::RUNNING);
            const bool hasFreeFrameSlot = std::any_of(frameSlotBusy.begin(), frameSlotBusy.end(), [](bool busy) { return !busy; });
            const bool canAdvanceNow    = (activePrepare && activePrepare->done->load(std::memory_order_acquire)) ||
                                          (!encodingQueue.empty() && encodingQueue.front()->done.load(std::memory_order_acquire)) ||
                                          (!inflightGpu.empty() && inflightGpu.front().serial <= backend.PollCompletedSerial()) ||
                                          (threads->AsyncCompletions().PendingCount() > 0 && !activePrepare) ||
                                          (running && !activePrepare && readyPrepared.size() < init.maxPendingPackets && !packetQueue.Empty()) ||
                                          (running && !readyPrepared.empty() && encodingQueue.size() < init.maxInflightEncodes && hasFreeFrameSlot);
            if (!canAdvanceNow) {
                (void)threads->Wakeup().Wait();
            }
        }
        ShutdownCoordinator();
    }

} // namespace sky::aurora
