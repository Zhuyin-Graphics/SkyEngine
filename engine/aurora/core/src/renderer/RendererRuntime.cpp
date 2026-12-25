#include "RendererRuntime.h"

#include "FrameOrchestrator.h"
#include <aurora/rhi/Device.h>
#include <aurora/rhi/Instance.h>

#include <algorithm>
#include <memory>
#include <thread>

namespace sky::aurora {
    namespace {

        RendererError MapBackendInitError(const FrameError &error)
        {
            const auto code = error.code == FrameErrorCode::DEVICE_LOST || error.cause.code == GpuErrorCode::DEVICE_LOST
                                  ? RendererErrorCode::DEVICE_LOST
                              : error.code == FrameErrorCode::OUT_OF_MEMORY ? RendererErrorCode::OUT_OF_MEMORY
                                                                            : RendererErrorCode::UNSUPPORTED;
            return {code, error.message.empty() ? "Backend initialization failed" : error.message};
        }

        class RuntimeRenderer final : public IRenderer {
        public:
            std::optional<RendererError> Init(const RendererInitInfo &info)
            {
                owner         = std::this_thread::get_id();
                auto acquired = Instance::Get()->Acquire({"Aurora Renderer",
                                                          "SkyEngine",
                                                          info.enableValidation,
                                                          info.backend,
                                                          info.vulkan,
                                                          {.transientPoolBytes    = info.transientPoolBytes,
                                                           .transientAliasingMode = info.transientAliasingMode}});
                if (const auto *error = std::get_if<GpuError>(&acquired)) {
                    return RendererError{error->code == GpuErrorCode::INVALID_ARGUMENT ? RendererErrorCode::NOT_READY : RendererErrorCode::UNSUPPORTED,
                                         "Renderer requires an available, exclusive backend device"};
                }
                deviceSession  = std::move(std::get<std::unique_ptr<Instance::DeviceSession>>(acquired));
                Device *device = deviceSession->GetDevice();

                RenderBackendInit rbInit{};
                rbInit.inflightFrames        = info.inflightFrames;
                rbInit.maxUploadBytes        = info.maxUploadBytesPerFrame;
                rbInit.gpuProfiling          = info.gpuProfiling;
                rbInit.transientAliasingMode = info.transientAliasingMode;
                rbInit.resourceDescriptors   = info.resourceDescriptors;
                rbInit.samplerDescriptors    = info.samplerDescriptors;
                rbInit.descriptorSets        = info.descriptorSets;
                auto createdBackend          = device->CreateRenderBackend(rbInit);
                if (const auto *error = std::get_if<FrameError>(&createdBackend)) {
                    return MapBackendInitError(*error);
                }
                backend = std::move(std::get<std::unique_ptr<IRenderBackend>>(createdBackend));
                if (!backend || backend->GetDeviceEpoch() == 0u) {
                    return RendererError{RendererErrorCode::UNSUPPORTED, "Backend could not initialize IRenderBackend"};
                }

                FrameOrchestratorInit orchInit{};
                orchInit.inflightFrames           = info.inflightFrames;
                orchInit.maxInflightEncodes       = info.inflightFrames;
                orchInit.maxPendingPackets        = info.maxPendingPackets;
                orchInit.maxOutstandingPackets    = info.maxPendingPackets + 1u;
                orchInit.frameWorkers             = std::max<uint32_t>({1u, info.prepareWorkers, info.encodeWorkers});
                orchInit.backgroundWorkers        = 2u;
                orchInit.prepareWorkers           = info.prepareWorkers;
                orchInit.encodeWorkers            = info.encodeWorkers;
                orchInit.maxPendingResourceBytes  = info.maxPendingResourceBytes;
                orchInit.allowHeadlessEmptySubmit = false;
                orchInit.autoShutdownOnDeviceLost = true;
                orchInit.resourceBudget.maxUploadBytesPerFrame = std::max<uint64_t>(info.maxUploadBytesPerFrame, 16ull * 1024 * 1024);
                orchInit.resourceBudget.maxInflightUploadBytes =
                    std::max<uint64_t>(info.maxUploadBytesPerFrame * info.inflightFrames, 64ull * 1024 * 1024);
                orchInit.resourceBudget.maxCpuDecodeBytes = std::max<uint64_t>(info.maxPendingResourceBytes, 128ull * 1024 * 1024);

                auto createdOrch = FrameOrchestrator::Create(*backend, orchInit);
                if (const auto *error = std::get_if<RendererError>(&createdOrch)) {
                    return *error;
                }
                orchestrator = std::move(std::get<std::unique_ptr<FrameOrchestrator>>(createdOrch));
                return {};
            }

            ~RuntimeRenderer() override
            {
                if (orchestrator) {
                    orchestrator->RequestShutdown();
                    orchestrator->Join();
                }
                if (backend) {
                    backend->SetWakeupCallback({});
                }
                orchestrator.reset();
                backend.reset();
                deviceSession.reset();
            }

            PacketSubmitResult TrySubmit(std::unique_ptr<FramePacket> &packet) override
            {
                if (std::this_thread::get_id() != owner) {
                    return {PacketSubmitStatus::REJECTED, {RendererErrorCode::INVALID_ARGUMENT, "Renderer submission requires its host thread"}};
                }
                return orchestrator->TrySubmit(packet);
            }

            size_t PollEvents(std::span<RendererEvent> destination) override
            {
                if (destination.empty() || std::this_thread::get_id() != owner) {
                    return 0;
                }
                return orchestrator->PollEvents(destination);
            }

            RendererState GetState() const override
            {
                if (!orchestrator) {
                    return RendererState::STOPPED;
                }
                switch (orchestrator->GetState()) {
                case OrchestratorState::STOPPED:
                    return RendererState::STOPPED;
                case OrchestratorState::DRAINING:
                    return RendererState::STOPPING;
                case OrchestratorState::DEVICE_LOST:
                case OrchestratorState::FAILED:
                    return RendererState::FAILED;
                default:
                    return RendererState::RUNNING;
                }
            }

            RendererInfo GetInfo() const override
            {
                return orchestrator ? orchestrator->GetInfo() : RendererInfo{};
            }

            void RequestShutdown() override
            {
                if (orchestrator) {
                    orchestrator->RequestShutdown();
                }
            }

            bool SetGpuProfilingEnabled(bool enabled) override
            {
                if (std::this_thread::get_id() != owner || !orchestrator) {
                    return false;
                }
                return orchestrator->SetGpuProfilingEnabled(enabled);
            }

            bool IsGpuProfilingEnabled() const override
            {
                return orchestrator ? orchestrator->IsGpuProfilingEnabled() : false;
            }

            bool SetTransientAliasingMode(TransientAliasingMode mode) override
            {
                if (std::this_thread::get_id() != owner || !orchestrator) {
                    return false;
                }
                return orchestrator->SetTransientAliasingMode(mode);
            }

            TransientAliasingMode GetTransientAliasingMode() const override
            {
                return orchestrator ? orchestrator->GetTransientAliasingMode() : TransientAliasingMode::OBJECT;
            }

            std::shared_ptr<RenderResourceHost> GetResourceHost() override
            {
                return orchestrator ? orchestrator->GetResourceHost() : nullptr;
            }

        private:
            // Destruction order: orchestrator -> backend -> deviceSession.
            std::thread::id                          owner;
            std::unique_ptr<Instance::DeviceSession> deviceSession;
            std::unique_ptr<IRenderBackend>          backend;
            std::unique_ptr<FrameOrchestrator>       orchestrator;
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
