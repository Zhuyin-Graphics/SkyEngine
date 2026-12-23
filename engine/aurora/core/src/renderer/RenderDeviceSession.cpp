#include "RenderDeviceSession.h"

#include "frame/ViewportMapping.h"

#include <array>
#include <span>

namespace sky::aurora {

    RenderDeviceSession::RenderDeviceSession(RendererInitInfo init, Instance &instance, std::shared_ptr<RuntimeEvents> events)
        : init(init), instance(instance), events(std::move(events))
    {
    }

    std::optional<RendererError> RenderDeviceSession::Initialize(std::function<void()> onEncodingWakeup)
    {
        auto acquired = instance.Acquire({"Aurora Renderer",
                                          "SkyEngine",
                                          init.enableValidation,
                                          init.backend,
                                          init.vulkan,
                                          {.transientPoolBytes    = init.transientPoolBytes,
                                           .transientAliasingMode = init.transientAliasingMode}});
        if (const auto *error = std::get_if<GpuError>(&acquired)) {
            return RendererError{error->code == GpuErrorCode::INVALID_ARGUMENT ? RendererErrorCode::NOT_READY : RendererErrorCode::UNSUPPORTED,
                                 "Renderer requires an available, exclusive backend device"};
        }
        session = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
        device  = session->GetDevice();

        DeviceFrameContextInitInfo info;
        info.inflightNum                     = init.inflightFrames;
        info.parallelNum                     = init.encodeWorkers;
        info.gpuProfiling                    = init.gpuProfiling;
        info.deviceEpoch                     = session->GetEpoch();
        info.allocations.stagingBytes        = init.maxUploadBytesPerFrame;
        info.allocations.resourceDescriptors = init.resourceDescriptors;
        info.allocations.samplerDescriptors  = init.samplerDescriptors;
        info.allocations.descriptorSets      = init.descriptorSets;
        context.reset(device->CreateFrameContext(info));
        if (!context || context->GetIdentity().deviceEpoch != info.deviceEpoch) {
            return RendererError{RendererErrorCode::UNSUPPORTED, "Backend could not initialize its frame context"};
        }
        if (onEncodingWakeup) {
            context->SetEncodingWakeup(std::move(onEncodingWakeup));
        }

        scheduler                 = std::make_unique<FrameScheduler>(*device, *context);
        const auto activeAliasing = device->GetTransientAliasingMode();
        const bool activeProfile  = context->IsGpuProfilingEnabled();
        bool       canProfile     = activeProfile;
        if (!activeProfile) {
            if (context->SetGpuProfilingEnabled(true)) {
                canProfile = context->IsGpuProfilingEnabled();
                context->SetGpuProfilingEnabled(false);
            }
        }
        events->info                 = {device->GetAPI(),    info.deviceEpoch, init.inflightFrames,
                                        init.prepareWorkers, init.encodeWorkers, activeAliasing};
        events->supportsGpuProfiling = canProfile;
        events->desiredGpuProfiling.store(activeProfile, std::memory_order_release);
        events->gpuProfilingActive.store(activeProfile, std::memory_order_release);
        events->desiredAliasingMode.store(static_cast<uint8_t>(activeAliasing), std::memory_order_release);
        events->aliasingModeActive.store(static_cast<uint8_t>(activeAliasing), std::memory_order_release);
        return {};
    }

    void RenderDeviceSession::SyncRuntimeSwitches()
    {
        if (!context || !device) {
            return;
        }
        const bool wantProfile = events->desiredGpuProfiling.load(std::memory_order_acquire);
        if (wantProfile != context->IsGpuProfilingEnabled()) {
            context->SetGpuProfilingEnabled(wantProfile);
            events->gpuProfilingActive.store(context->IsGpuProfilingEnabled(), std::memory_order_release);
        }
        const auto wantAliasing = static_cast<TransientAliasingMode>(events->desiredAliasingMode.load(std::memory_order_acquire));
        if (wantAliasing != device->GetTransientAliasingMode()) {
            device->SetTransientAliasingMode(wantAliasing);
            events->aliasingModeActive.store(static_cast<uint8_t>(device->GetTransientAliasingMode()), std::memory_order_release);
        }
    }

    void RenderDeviceSession::OutputError(const OutputProgress &progress, std::optional<RendererError> &terminal)
    {
        if (progress.kind != OutputProgressKind::FAILED) {
            return;
        }
        const auto  code    = progress.error.code == GpuErrorCode::DEVICE_LOST   ? RendererErrorCode::DEVICE_LOST
                              : progress.error.code == GpuErrorCode::UNSUPPORTED ? RendererErrorCode::UNSUPPORTED
                                                                                 : RendererErrorCode::NOT_READY;
        const char *message = code == RendererErrorCode::UNSUPPORTED ? "Viewport presentation is unsupported" : "Viewport is unavailable";
        RendererError error{code, std::string(message) + " (native=" + std::to_string(progress.error.nativeCode) + ")"};
        const auto    reported = failedOutputs.find(progress.viewport.index);
        if (reported == failedOutputs.end() || reported->second != progress.disposition) {
            events->Push(ViewportFailed{progress.viewport, error, progress.disposition == OutputFailureDisposition::REPLACE});
            failedOutputs[progress.viewport.index] = progress.disposition;
        }
        if (error.code == RendererErrorCode::DEVICE_LOST || error.code == RendererErrorCode::UNSUPPORTED ||
            progress.disposition == OutputFailureDisposition::SHUTDOWN) {
            terminal = error;
        }
    }

    void RenderDeviceSession::UpdateOutput(const CpuViewportState &viewport, std::optional<RendererError> &terminal)
    {
        if (terminal) {
            return;
        }
        const auto existing = outputs.find(viewport.id.index);
        if (existing != outputs.end() && existing->second->cpu.id == viewport.id) {
            if (existing->second->cpu.revision != viewport.revision) {
                if (viewport.desc.kind == ViewportKind::NATIVE_WINDOW) {
                    const auto resized = scheduler->RequestResize(viewport.id, viewport.desc.extent);
                    if (const auto *error = std::get_if<FrameError>(&resized)) {
                        terminal = MapFrameError(*error);
                    }
                }
                existing->second      = std::make_shared<RuntimeOutput>();
                existing->second->cpu = viewport;
            }
            return;
        }
        RuntimeOutput output;
        output.cpu = viewport;
        if (viewport.desc.kind == ViewportKind::NATIVE_WINDOW) {
            SwapChain::Descriptor descriptor;
            descriptor.window          = reinterpret_cast<void *>(viewport.desc.nativeWindow);
            descriptor.width           = viewport.desc.extent.width;
            descriptor.height          = viewport.desc.extent.height;
            descriptor.preferredFormat = viewport.desc.format;
            SwapChainPtr swapchain(device->CreateSwapChain(descriptor));
            if (!swapchain) {
                OutputError({viewport.id, OutputProgressKind::FAILED, {GpuErrorCode::OUT_OF_MEMORY}}, terminal);
                return;
            }
            auto added = scheduler->AddOutput(viewport.id, std::move(swapchain));
            if (const auto *error = std::get_if<FrameError>(&added)) {
                OutputError({viewport.id, OutputProgressKind::FAILED, error->cause}, terminal);
                return;
            }
        }
        outputs[viewport.id.index] = std::make_shared<RuntimeOutput>(std::move(output));
    }

    void RenderDeviceSession::OnViewportRetired(ViewportId id, std::optional<RendererError> &terminal)
    {
        failedOutputs.erase(id.index);
        const auto found = outputs.find(id.index);
        if (found != outputs.end() && found->second->cpu.id == id) {
            if (found->second->cpu.desc.kind == ViewportKind::NATIVE_WINDOW) {
                closing.insert({id.index, id.generation});
                const auto req = scheduler->RequestClose(id);
                if (const auto *error = std::get_if<FrameError>(&req)) {
                    terminal = MapFrameError(*error);
                }
            }
            outputs.erase(found);
        }
    }

    void RenderDeviceSession::SnapshotOutputs(CpuSceneStore &store, std::optional<RendererError> &terminal)
    {
        snapshots.clear();
        for (const auto view : store.SelectPrepareInputs().views) {
            const auto *viewport = store.FindViewport(store.FindView(view)->desc.output);
            if (!outputs.contains(viewport->id.index)) {
                UpdateOutput(*viewport, terminal);
            }
        }
        for (const auto &[index, output] : outputs) {
            if (output->cpu.desc.kind != ViewportKind::NATIVE_WINDOW) {
                continue;
            }
            auto queried = scheduler->BeginViewport(output->cpu.id);
            if (const auto *snapshot = std::get_if<OutputSnapshot>(&queried)) {
                failedOutputs.erase(output->cpu.id.index);
                snapshots.push_back(*snapshot);
                store.SetViewportSurface(output->cpu.id, {ViewportMapping{snapshot->extent, snapshot->transform}.LogicalExtent(),
                                                          snapshot->format, snapshot->transform, snapshot->revision});
            } else {
                store.SetViewportSurface(output->cpu.id, {});
                OutputError(std::get<OutputProgress>(queried), terminal);
            }
        }
    }

    void RenderDeviceSession::PumpOutputs(std::optional<RendererError> &terminal)
    {
        if (!scheduler) {
            return;
        }
        std::array<OutputProgress, 64> progress;
        const auto                     count = scheduler->Pump(progress);
        for (const auto &output : std::span(progress).first(count)) {
            if (output.kind == OutputProgressKind::CLOSED) {
                closed.insert({output.viewport.index, output.viewport.generation});
            }
            OutputError(output, terminal);
        }
    }

    bool RenderDeviceSession::IsViewportClosing(ViewportId id) const noexcept
    {
        const auto key = std::pair{id.index, id.generation};
        return closing.contains(key) && !closed.contains(key);
    }

    void RenderDeviceSession::CompleteViewportClose(ViewportId id)
    {
        const auto key = std::pair{id.index, id.generation};
        closing.erase(key);
        closed.erase(key);
    }

    bool RenderDeviceSession::HasClosingOutputs() const noexcept
    {
        return !closing.empty();
    }

    void RenderDeviceSession::WaitIdle() noexcept
    {
        if (device) {
            device->WaitIdle();
        }
    }

    void RenderDeviceSession::ClearOutputs() noexcept
    {
        outputs.clear();
        snapshots.clear();
    }

    void RenderDeviceSession::ShutdownContextAndScheduler() noexcept
    {
        outputs.clear();
        snapshots.clear();
        scheduler.reset();
        samplerCache.Clear();
        if (context) {
            context->SetEncodingWakeup({});
        }
        context.reset();
    }

    void RenderDeviceSession::ShutdownDevice() noexcept
    {
        session.reset();
        device = nullptr;
    }

} // namespace sky::aurora
