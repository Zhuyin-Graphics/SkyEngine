//
// Created on 2026/10/17.
//

#include "RendererRuntime.h"

#include "FrameOrchestrator.h"
#include "RuntimeShared.h"
#include <aurora/rhi/Instance.h>

#include <memory>
#include <thread>

namespace sky::aurora {
    namespace {
        class RuntimeRenderer final : public IRenderer {
        public:
            std::optional<RendererError> Init(const RendererInitInfo &info)
            {
                owner  = std::this_thread::get_id();
                events = std::make_shared<RuntimeEvents>();
                CpuCoordinatorInit cpu;
                cpu.maxPendingPackets        = info.maxPendingPackets;
                cpu.maxOutstandingResults    = info.maxPendingPackets + 1;
                cpu.prepare.workers          = info.prepareWorkers;
                cpu.prepare.maxParallelNodes = std::max<uint32_t>(256u, info.prepareWorkers * 256u);
                cpu.prepare.maxOutputRecords = 262144;
                cpu.prepare.maxOutputBytes   = 64ull * 1024 * 1024;
                return coordinator.Init(cpu, {}, std::make_unique<RuntimeFrameOrchestrator>(info, *Instance::Get(), events));
            }
            ~RuntimeRenderer() override
            {
                coordinator.RequestShutdown();
                coordinator.Join();
            }
            PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &packet) override
            {
                if (std::this_thread::get_id() != owner) {
                    return {PacketSubmitStatus::REJECTED, {RendererErrorCode::INVALID_ARGUMENT, "Renderer submission requires its host thread"}};
                }
                return coordinator.TrySubmit(packet);
            }
            size_t PollEvents(std::span<RendererEvent> destination) override
            {
                if (destination.empty() || std::this_thread::get_id() != owner) {
                    return 0;
                }
                // Unconditionally drain completed coordinator receipts so partial polls never starve TrySubmit.
                while (true) {
                    size_t before  = 0;
                    bool   stopped = false;
                    {
                        std::lock_guard lock(events->mutex);
                        before  = events->events.size();
                        stopped = events->stoppedPublished;
                    }
                    if (stopped) {
                        break;
                    }
                    detail::DrainRuntimeCompletions(coordinator, *events);
                    size_t after = 0;
                    {
                        std::lock_guard lock(events->mutex);
                        after = events->events.size();
                    }
                    if (after == before) {
                        break;
                    }
                }
                std::lock_guard lock(events->mutex);
                size_t          count = 0;
                while (count < destination.size() && !events->events.empty()) {
                    destination[count++] = std::move(events->events.front());
                    events->events.pop_front();
                }
                return count;
            }
            RendererState GetState() const override
            {
                switch (coordinator.GetState()) {
                case CpuCoordinatorState::STOPPED: return RendererState::STOPPED;
                case CpuCoordinatorState::STOPPING: return events->failed ? RendererState::FAILED : RendererState::STOPPING;
                default: return RendererState::RUNNING;
                }
            }
            RendererInfo GetInfo() const override
            {
                return events->SnapshotInfo();
            }
            void RequestShutdown() override
            {
                coordinator.RequestShutdown();
            }
            bool SetGpuProfilingEnabled(bool enabled) override
            {
                if (std::this_thread::get_id() != owner || (enabled && !events->supportsGpuProfiling)) {
                    return false;
                }
                events->desiredGpuProfiling.store(enabled, std::memory_order_release);
                coordinator.Wake();
                return true;
            }
            bool IsGpuProfilingEnabled() const override
            {
                return events->desiredGpuProfiling.load(std::memory_order_acquire);
            }
            bool SetTransientAliasingMode(TransientAliasingMode mode) override
            {
                if (std::this_thread::get_id() != owner || !IsValidTransientAliasingMode(mode)) {
                    return false;
                }
                events->desiredAliasingMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
                coordinator.Wake();
                return true;
            }
            TransientAliasingMode GetTransientAliasingMode() const override
            {
                return static_cast<TransientAliasingMode>(events->desiredAliasingMode.load(std::memory_order_acquire));
            }

        private:
            std::thread::id                owner;
            std::shared_ptr<RuntimeEvents> events;
            CpuRenderCoordinator           coordinator;
        };
    } // namespace

    RendererCreateResult CreateRuntimeRenderer(const RendererInitInfo &info)
    {
        auto renderer = std::make_unique<RuntimeRenderer>();
        if (auto error = renderer->Init(info)) {
            return *error;
        }
        return std::unique_ptr<IRenderer>(std::move(renderer));
    }
} // namespace sky::aurora
