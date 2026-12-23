#include "FrameGraphSession.h"

#include <algorithm>
#include <aurora/renderer/IRenderStageContributor.h>
#include <memory>

namespace sky::aurora {

    FrameGraphSession::FrameGraphSession(RenderDeviceSession &deviceSession, ResourceCatalog &catalog, ResourceUploader &uploader,
                                         const std::map<ResourceKey, ResourceTicket> &tickets)
        : deviceSession(deviceSession), catalog(catalog), uploader(uploader), tickets(tickets)
    {
    }

    void FrameGraphSession::BuildAndDispatch(PreparedRenderFrame           frame,
                                             std::vector<EncodingFrame>   &encoding,
                                             std::optional<RendererError> &terminal,
                                             const DiscardCallback        &onDiscard)
    {
        const auto     buildStart = RuntimeClock::now();
        FrameGraphWork graph;
        graph.encoding.sequence     = frame.inputs.prepared->packetSequence;
        graph.encoding.lease        = frame.inputs.lease;
        graph.encoding.features     = frame.features;
        graph.encoding.cpuTelemetry = frame.cpuTelemetry;
        // Drop graph borrowers before abandoning outputs or returning the slot.
        const auto fail = [&](const FrameError &error) {
            graph.outputBatch.outputs.clear();
            graph.builder.Reset();
            onDiscard(graph.encoding, error);
        };
        if (auto error = PrepareFrameFeatures(frame)) {
            fail(*error);
            return;
        }
        if (auto error = PrepareGraphResources(frame, graph)) {
            fail(*error);
            return;
        }
        if (auto error = AcquireFrameOutputs(frame, graph, terminal)) {
            fail(*error);
            return;
        }
        FrameComposer composer(*deviceSession.GetDevice(), *deviceSession.GetContext(), graph.builder, frame.inputs, &deviceSession.GetSamplerCache());
        if (auto error = ImportResourceImages(frame, graph, composer)) {
            fail(*error);
            return;
        }
        if (auto error = ImportFrameOutputs(frame, graph, composer)) {
            fail(*error);
            return;
        }
        if (auto error = BuildFeaturePasses(frame, graph, composer)) {
            fail(*error);
            return;
        }
        FinalizeFrameOutputs(frame, graph, composer);
        graph.encoding.statistics                    = composer.TakeImageStatistics();
        const auto uploadStats                       = composer.GetUploadTelemetry();
        graph.encoding.cpuTelemetry.uploadPages      = uploadStats.pages;
        graph.encoding.cpuTelemetry.uploadCopyPasses = uploadStats.copyPasses;
        graph.encoding.cpuTelemetry.uploadBytes      = uploadStats.bytes;
        if (auto error = AppendReadbacks(frame, graph)) {
            fail(*error);
            return;
        }
        graph.encoding.cpuTelemetry.buildGraphMs = ElapsedMs(buildStart, RuntimeClock::now());
        if (auto error = DispatchFrame(frame, graph, encoding, terminal)) {
            fail(*error);
            return;
        }
    }

    std::optional<FrameError> FrameGraphSession::PrepareFrameFeatures(PreparedRenderFrame &frame)
    {
        class FeaturePreparation final : public FrameFeaturePrepareContext {
        public:
            FeaturePreparation(Device &device, RendererInfo info, const FrameBuildInputs &inputs) : device(device), info(info), inputs(inputs)
            {
            }
            RendererInfo GetRendererInfo() const override
            {
                return info;
            }
            const FrameBuildInputs &GetInputs() const override
            {
                return inputs;
            }
            std::variant<FrameError, ShaderPtr> CreateShader(const RenderTechniqueData &source) override
            {
                return CreateFrameShader(device, source);
            }
            std::variant<FrameError, BufferPtr> CreatePersistentBuffer(const Buffer::Descriptor &desc) override
            {
                if (!desc.size || !desc.usage)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent buffer requires size and usage"};
                auto buffer = BufferPtr(device.CreateBuffer(desc));
                if (!buffer)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Persistent buffer creation failed"};
                return buffer;
            }

        private:
            Device                 &device;
            RendererInfo            info;
            const FrameBuildInputs &inputs;
        } preparation(*deviceSession.GetDevice(), deviceSession.GetEvents().SnapshotInfo(), frame.inputs);

        std::erase_if(frame.features, [](const auto &feature) { return !feature.CanBuild(); });
        std::erase_if(frame.sceneExtensions, [](const auto &extension) { return !extension.CanBuild(); });
        for (const auto &use : frame.sceneExtensions) {
            const auto &extension = use.lease->registration.extension;
            if (std::none_of(frame.inputs.prepared->extensions.begin(), frame.inputs.prepared->extensions.end(),
                             [&](const auto &payload) { return payload.feature == extension->GetName(); }))
                continue;
            if (auto *contributor = extension->AsStageContributor()) {
                if (const auto result = contributor->OnPrepare(preparation); std::holds_alternative<FrameError>(result))
                    return std::get<FrameError>(result);
            } else if (const auto result = extension->Prepare(preparation); std::holds_alternative<FrameError>(result)) {
                return std::get<FrameError>(result);
            }
            frame.inputs.sceneExtensions.push_back({use.lease->scene->registration.name, extension});
        }
        for (const auto &feature : frame.features) {
            const auto prepared = feature.lease->registration.feature->Prepare(preparation);
            if (const auto *error = std::get_if<FrameError>(&prepared)) {
                return *error;
            }
        }
        return {};
    }

    std::optional<FrameError> FrameGraphSession::PrepareGraphResources(PreparedRenderFrame &frame, FrameGraphWork &graph)
    {
        std::vector<ResourceTicket> requested;
        requested.reserve(tickets.size());
        for (const auto &[key, ticket] : tickets) {
            requested.push_back(ticket);
        }
        auto uploaded = uploader.Prepare(graph.encoding.lease, graph.builder, requested);
        if (const auto *error = std::get_if<FrameError>(&uploaded)) {
            return *error;
        }
        graph.encoding.upload = std::get<ResourceUploadBatch>(uploaded).id;
        for (auto &pin : frame.resources.pins) {
            if (pin->backing)
                continue;
            if (auto resident = catalog.ResolveResident(pin->cpu->resource)) {
                pin = std::move(resident);
                continue;
            }
            const auto found = tickets.find(MakeResourceKey(pin->cpu->resource));
            if (found == tickets.end())
                continue;
            const auto backing = uploader.ResolveBackingInGraph(graph.encoding.upload, found->second, graph.builder);
            if (!backing)
                continue;
            const auto local = uploader.ResolveInGraph(graph.encoding.upload, found->second, graph.builder);
            if (const auto *handle = std::get_if<GraphBufferHandle>(&local))
                graph.localBuffers.push_back({pin->cpu->resource, *handle});
            if (const auto *handle = std::get_if<GraphImageHandle>(&local))
                graph.localImages.emplace_back(pin->cpu->resource, *handle);
            pin = std::make_shared<const ResourceVersionLease>(ResourceVersionLease{pin->cpu, backing});
        }
        return {};
    }

    bool FrameGraphSession::NeedsOutput(const PreparedRenderFrame &frame, ViewportId id) const
    {
        const auto enabled = [&](Name name) {
            return std::any_of(frame.features.begin(), frame.features.end(),
                               [&](const auto &feature) { return feature.lease->registration.name == name; });
        };
        return std::any_of(frame.inputs.prepared->views.begin(), frame.inputs.prepared->views.end(),
                           [&](const auto &view) { return view.view.output == id; }) ||
               std::any_of(frame.inputs.prepared->extensions.begin(), frame.inputs.prepared->extensions.end(), [&](const auto &payload) {
                   return enabled(payload.feature) && std::find(payload.outputs.begin(), payload.outputs.end(), id) != payload.outputs.end();
               });
    }

    std::optional<FrameError>
    FrameGraphSession::AcquireFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, std::optional<RendererError> &terminal)
    {
        std::erase_if(frame.features, [](const auto &feature) { return !feature.CanBuild(); });
        std::erase_if(frame.sceneExtensions, [](const auto &extension) { return !extension.CanBuild(); });
        std::erase_if(frame.inputs.sceneExtensions, [&](const auto &entry) {
            return std::none_of(frame.sceneExtensions.begin(), frame.sceneExtensions.end(),
                                [&](const auto &use) { return use.lease->registration.extension == entry.extension; });
        });
        std::erase_if(frame.outputs, [&](const auto &output) { return !NeedsOutput(frame, output.viewport); });
        auto acquired = deviceSession.GetScheduler()->Acquire(graph.encoding.lease, frame.outputs);
        if (const auto *error = std::get_if<FrameError>(&acquired)) {
            return *error;
        }
        graph.outputBatch = std::move(std::get<OutputAcquireBatch>(acquired));
        for (const auto &progress : graph.outputBatch.skipped) {
            deviceSession.OutputError(progress, terminal);
        }
        return {};
    }

    std::optional<FrameError>
    FrameGraphSession::ImportResourceImages(const PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer)
    {
        auto *context = deviceSession.GetContext();
        for (const auto &pin : frame.resources.pins) {
            const auto *backing = pin->backing ? std::get_if<ResourceImageBacking>(pin->backing.get()) : nullptr;
            if (!backing)
                continue;
            const auto local = std::find_if(graph.localImages.begin(), graph.localImages.end(),
                                            [&](const auto &entry) { return entry.first == pin->cpu->resource; });
            if (local != graph.localImages.end()) {
                composer.AddImage(local->first, local->second);
                continue;
            }
            FrameGraphImage image;
            image.image       = backing->image;
            image.descriptor  = backing->descriptor;
            image.initial     = backing->state;
            image.final       = backing->state;
            image.initialized = true;
            if (backing->tracking) {
                const auto tracked = context->GetResourceState(FrameResource{backing->image});
                if (const auto *error = std::get_if<FrameError>(&tracked)) {
                    return *error;
                }
                image.initial = std::get<ImageBoundaryState>(std::get<FrameResourceStateSnapshot>(tracked).accepted.state);
            }
            auto imported = graph.builder.Import(std::move(image));
            if (const auto *error = std::get_if<FrameError>(&imported)) {
                return *error;
            }
            composer.AddImage(pin->cpu->resource, std::get<GraphImageHandle>(imported));
        }
        return {};
    }

    std::optional<FrameError> FrameGraphSession::ImportFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer)
    {
        auto *device = deviceSession.GetDevice();
        for (const auto &[index, version] : frame.outputVersions) {
            auto &output = *version;
            if (!NeedsOutput(frame, output.cpu.id))
                continue;
            FrameGraphImage  image;
            Extent2D         extent          = output.cpu.desc.extent;
            SurfaceTransform transform       = SurfaceTransform::IDENTITY;
            uint64_t         surfaceRevision = 0;
            if (output.cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                const auto borrowed = std::find_if(graph.outputBatch.outputs.begin(), graph.outputBatch.outputs.end(),
                                                   [&](const auto &item) { return item.snapshot.viewport == output.cpu.id; });
                if (borrowed == graph.outputBatch.outputs.end())
                    continue;
                image           = borrowed->image;
                extent          = borrowed->snapshot.extent;
                transform       = borrowed->snapshot.transform;
                surfaceRevision = borrowed->snapshot.revision;
            } else {
                if (!extent.width || !extent.height)
                    continue;
                if (!output.image) {
                    output.descriptor.format = output.cpu.desc.format;
                    output.descriptor.extent = {extent.width, extent.height, 1};
                    output.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::SAMPLED;
                    output.image             = ImagePtr(device->CreateImage(output.descriptor));
                    if (!output.image) {
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Offscreen output allocation failed"};
                    }
                }
                image.image       = output.image;
                image.descriptor  = output.descriptor;
                image.initial     = output.initialized ? ImageLayout::GENERAL : ImageLayout::UNDEFINED;
                image.final       = ImageLayout::GENERAL;
                image.initialized = output.initialized;
            }
            const auto format   = image.descriptor.format;
            const auto imported = graph.builder.Import(std::move(image));
            if (const auto *error = std::get_if<FrameError>(&imported)) {
                return *error;
            }
            const FrameOutputInfo outputInfo{output.cpu.id, surfaceRevision, extent, format};
            frame.inputs.outputs.push_back(outputInfo);
            composer.AddOutput({outputInfo, std::get<GraphImageHandle>(imported), output.cpu.revision, transform, false},
                               output.cpu.desc.kind == ViewportKind::OFFSCREEN);
        }
        return {};
    }

    std::optional<FrameError>
    FrameGraphSession::BuildFeaturePasses(const PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer)
    {
        graph.encoding.features = frame.features;
        auto indexed            = BuildPreparedRasterIndex(frame.resources, frame.meshes, frame.materials, graph.localBuffers);
        if (const auto *error = std::get_if<FrameError>(&indexed))
            return *error;
        const auto &index = std::get<PreparedRasterIndex>(indexed);
        for (const auto &sourceView : frame.inputs.prepared->views) {
            const auto target = composer.GetOutput(sourceView.view.output);
            if (!target)
                continue;
            const auto unavailable = [&](const auto &draw) { return !index.GeometryReady(draw); };
            const bool needsFilter = std::any_of(sourceView.draws.begin(), sourceView.draws.end(), unavailable) ||
                                     std::any_of(sourceView.shadowCasters.begin(), sourceView.shadowCasters.end(), unavailable);
            std::optional<PreparedViewData> filteredCopy;
            const PreparedViewData         *activeView = &sourceView;
            if (needsFilter) {
                filteredCopy.emplace(sourceView);
                std::erase_if(filteredCopy->draws, unavailable);
                std::erase_if(filteredCopy->shadowCasters, unavailable);
                activeView = &*filteredCopy;
            }
            composer.SetPreparedView(activeView, &index);
            for (const auto &feature : frame.features) {
                const auto built = feature.lease->registration.feature->BuildView(composer, *activeView);
                if (const auto *error = std::get_if<FrameError>(&built)) {
                    composer.SetPreparedView(nullptr, nullptr);
                    return *error;
                }
            }
        }
        composer.SetPreparedView(nullptr, nullptr);
        for (const auto &payload : frame.inputs.prepared->extensions) {
            const auto feature = std::find_if(frame.features.begin(), frame.features.end(),
                                              [&](const auto &entry) { return entry.lease->registration.name == payload.feature; });
            if (feature == frame.features.end())
                continue;
            const auto built = feature->lease->registration.feature->BuildFrame(composer, payload);
            if (const auto *error = std::get_if<FrameError>(&built)) {
                return *error;
            }
        }
        return {};
    }

    void FrameGraphSession::FinalizeFrameOutputs(PreparedRenderFrame &frame, FrameGraphWork &graph, FrameComposer &composer)
    {
        auto *scheduler = deviceSession.GetScheduler();
        for (const auto &[index, version] : frame.outputVersions) {
            const auto target = composer.GetOutput(version->cpu.id);
            if (target && target->exportRequested) {
                graph.renderedImages[index] = target->color;
                if (version->cpu.desc.kind == ViewportKind::OFFSCREEN)
                    graph.encoding.offscreen.push_back(version);
            } else if (version->cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                scheduler->AbandonOutput(graph.encoding.lease, version->cpu.id);
            }
        }
        if (!frame.features.empty() || !frame.sceneExtensions.empty()) {
            graph.featureOwners =
                std::make_shared<const FrameFeatureOwners>(FrameFeatureOwners{std::move(frame.features), std::move(frame.sceneExtensions)});
            scheduler->Retain(graph.encoding.lease, graph.featureOwners);
        }
        graph.outputBatch.outputs.clear();
    }

    std::optional<FrameError> FrameGraphSession::AppendReadbacks(const PreparedRenderFrame &frame, FrameGraphWork &graph)
    {
        const auto &init          = deviceSession.GetInit();
        auto       *device        = deviceSession.GetDevice();
        uint64_t    readbackBytes = 0;
        for (const auto &statistics : graph.encoding.statistics) {
            readbackBytes += statistics.buffer->GetSize();
        }
        if (readbackBytes > init.maxPendingResourceBytes) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Statistics exceed the frame readback budget"};
        }
        for (const auto id : frame.readbacks) {
            const auto found = frame.outputVersions.find(id.index);
            if (found == frame.outputVersions.end() || found->second->cpu.id != id || found->second->cpu.desc.kind != ViewportKind::OFFSCREEN ||
                !graph.renderedImages.contains(id.index) ||
                (found->second->cpu.desc.format != PixelFormat::RGBA8_UNORM && found->second->cpu.desc.format != PixelFormat::RGBA8_SRGB)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Readback requires a rendered RGBA8 offscreen viewport"};
            }
            const auto     extent = found->second->cpu.desc.extent;
            const uint64_t pixels = uint64_t(extent.width) * extent.height;
            if (pixels > (init.maxPendingResourceBytes - readbackBytes) / 4) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Readback byte budget exceeded"};
            }
            readbackBytes += pixels * 4;
            Buffer::Descriptor descriptor;
            descriptor.size   = pixels * 4;
            descriptor.usage  = BufferUsageFlagBit::TRANSFER_DST;
            descriptor.memory = device->GetAPI() == API::DX12 ? MemoryType::GPU_TO_CPU : MemoryType::CPU_ONLY;
            BufferPtr buffer(device->CreateBuffer(descriptor));
            if (!buffer) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Readback allocation failed"};
            }
            const auto imported = graph.builder.Import(buffer, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false);
            if (const auto *error = std::get_if<FrameError>(&imported)) {
                return *error;
            }
            const auto renderedImage = graph.renderedImages.find(id.index);
            if (renderedImage == graph.renderedImages.end()) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Missing rendered output image for readback"};
            }
            BufferImageCopyPass copy;
            copy.buffer             = std::get<GraphBufferHandle>(imported);
            copy.image              = renderedImage->second;
            copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
            copy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
            copy.region.imageExtent = {extent.width, extent.height, 1};
            copy.sideEffect         = true;
            const auto copied       = graph.builder.Copy(copy);
            if (const auto *error = std::get_if<FrameError>(&copied)) {
                return *error;
            }
            graph.encoding.readbacks.push_back({id, extent, found->second->cpu.desc.format, std::move(buffer)});
        }
        return {};
    }

    std::optional<FrameError> FrameGraphSession::DispatchFrame(PreparedRenderFrame         &frame,
                                                               FrameGraphWork              &graph,
                                                               std::vector<EncodingFrame>  &encoding,
                                                               std::optional<RendererError> &terminal)
    {
        auto       *context   = deviceSession.GetContext();
        auto       *scheduler = deviceSession.GetScheduler();
        auto       *device    = deviceSession.GetDevice();
        const auto &init      = deviceSession.GetInit();
        auto       &events    = deviceSession.GetEvents();

        const auto retained = graph.builder.KeepAlive(std::make_shared<const std::pair<FrozenResourceCatalog, decltype(graph.featureOwners)>>(
            std::move(frame.resources), std::move(graph.featureOwners)));
        if (const auto *error = std::get_if<FrameError>(&retained)) {
            return *error;
        }
        auto frozen = graph.builder.Freeze();
        if (const auto *error = std::get_if<FrameError>(&frozen)) {
            return *error;
        }
        const auto compileStart = RuntimeClock::now();
        auto       compiled     = context->Compile(graph.encoding.lease, std::move(std::get<std::shared_ptr<const FrozenFrameGraph>>(frozen)));
        graph.encoding.cpuTelemetry.compileMs = ElapsedMs(compileStart, RuntimeClock::now());
        if (std::holds_alternative<FrameNoWork>(compiled)) {
            for (const auto &feature : graph.encoding.features) {
                feature.lease->registration.feature->OnFrameDiscarded(graph.encoding.sequence);
            }
            graph.builder.Reset();
            scheduler->Abandon(graph.encoding.lease);
            if (graph.encoding.upload) {
                const auto discarded = uploader.Discard(graph.encoding.upload);
                if (const auto *error = std::get_if<FrameError>(&discarded)) {
                    terminal = MapFrameError(*error);
                }
            }
            const auto discarded = context->DiscardUnsubmitted(graph.encoding.lease);
            if (const auto *error = std::get_if<FrameError>(&discarded)) {
                terminal = MapFrameError(*error);
            }
            if (graph.encoding.sequence) {
                if (terminal) {
                    events.Push(RendererFailure{graph.encoding.sequence, *terminal});
                } else {
                    FrameGraphTelemetry telemetry;
                    telemetry.prepareWorkers        = init.prepareWorkers;
                    telemetry.encodeWorkers         = init.encodeWorkers;
                    telemetry.prepareChunks         = graph.encoding.cpuTelemetry.prepareChunks;
                    telemetry.prepareSerialFallback = graph.encoding.cpuTelemetry.prepareSerialFallback;
                    telemetry.applyMs               = graph.encoding.cpuTelemetry.applyMs;
                    telemetry.prepareMs             = graph.encoding.cpuTelemetry.prepareMs;
                    telemetry.buildGraphMs          = graph.encoding.cpuTelemetry.buildGraphMs;
                    telemetry.compileMs             = graph.encoding.cpuTelemetry.compileMs;
                    telemetry.totalCpuMs            = telemetry.applyMs + telemetry.prepareMs + telemetry.buildGraphMs + telemetry.compileMs;
                    telemetry.aliasingMode          = device->GetTransientAliasingMode();
                    events.Push(FrameCompleted{graph.encoding.sequence, 0, {}, {}, telemetry});
                }
            }
            return {};
        }
        if (const auto *error = std::get_if<FrameError>(&compiled)) {
            return *error;
        }
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->Dispatch(plan);
        if (const auto *error = std::get_if<FrameError>(&dispatched)) {
            plan.reset();
            return *error;
        }
        graph.encoding.dispatchTime = RuntimeClock::now();
        graph.encoding.ticket       = std::get<EncodingTicket>(dispatched);
        encoding.push_back(std::move(graph.encoding));
        return {};
    }

} // namespace sky::aurora
