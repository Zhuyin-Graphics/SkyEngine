#pragma once

#include "RuntimeShared.h"

#include <aurora/rhi/Instance.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Owns the native GPU DeviceSession, DeviceFrameContext, FrameScheduler, sampler cache, and outputs.
    class RenderDeviceSession final {
    public:
        RenderDeviceSession(RendererInitInfo init, Instance &instance, std::shared_ptr<RuntimeEvents> events);
        ~RenderDeviceSession() = default;

        RenderDeviceSession(const RenderDeviceSession &)            = delete;
        RenderDeviceSession &operator=(const RenderDeviceSession &) = delete;

        std::optional<RendererError> Initialize(std::function<void()> onEncodingWakeup);
        void                         SyncRuntimeSwitches();

        void OutputError(const OutputProgress &progress, std::optional<RendererError> &terminal);
        void UpdateOutput(const CpuViewportState &viewport, std::optional<RendererError> &terminal);
        void OnViewportRetired(ViewportId id, std::optional<RendererError> &terminal);
        void SnapshotOutputs(CpuSceneStore &store, std::optional<RendererError> &terminal);
        void PumpOutputs(std::optional<RendererError> &terminal);

        bool IsViewportClosing(ViewportId id) const noexcept;
        void CompleteViewportClose(ViewportId id);
        bool HasClosingOutputs() const noexcept;

        void WaitIdle() noexcept;
        void ClearOutputs() noexcept;
        void ShutdownContextAndScheduler() noexcept;
        void ShutdownDevice() noexcept;

        const RendererInitInfo                                   &GetInit() const noexcept { return init; }
        RuntimeEvents                                            &GetEvents() noexcept { return *events; }
        Device                                                   *GetDevice() const noexcept { return device; }
        DeviceFrameContext                                       *GetContext() const noexcept { return context.get(); }
        FrameScheduler                                           *GetScheduler() const noexcept { return scheduler.get(); }
        FrameSamplerCache                                        &GetSamplerCache() noexcept { return samplerCache; }
        const std::map<uint32_t, std::shared_ptr<RuntimeOutput>> &GetOutputs() const noexcept { return outputs; }
        std::vector<OutputSnapshot>                               TakeSnapshots() noexcept { return std::move(snapshots); }

    private:
        RendererInitInfo                                   init;
        Instance                                          &instance;
        std::shared_ptr<RuntimeEvents>                     events;
        std::unique_ptr<Instance::DeviceSession>           session;
        Device                                            *device = nullptr;
        std::unique_ptr<DeviceFrameContext>                context;
        std::unique_ptr<FrameScheduler>                    scheduler;
        FrameSamplerCache                                  samplerCache;
        std::map<uint32_t, std::shared_ptr<RuntimeOutput>> outputs;
        std::map<uint32_t, OutputFailureDisposition>       failedOutputs;
        std::set<std::pair<uint32_t, uint32_t>>            closed;
        std::set<std::pair<uint32_t, uint32_t>>            closing;
        std::vector<OutputSnapshot>                        snapshots;
    };

} // namespace sky::aurora
