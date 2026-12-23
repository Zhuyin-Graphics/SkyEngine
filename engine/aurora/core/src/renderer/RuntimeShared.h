#pragma once

#include "frame/FrameScheduler.h"
#include "graph/FrameComposer.h"
#include "graph/FrameFeatureRegistry.h"
#include "graph/FrameGraphBuilder.h"
#include "graph/PreparedRaster.h"
#include "resource/ResourceCatalog.h"
#include "scene/CpuSceneStore.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace sky::aurora {

    using ResourceKey  = std::tuple<Uuid, uint64_t, uint64_t, uint64_t>;
    using RuntimeClock = std::chrono::steady_clock;

    inline ResourceKey MakeResourceKey(const RenderResourceKey &key)
    {
        return {key.product, key.usageVariant, key.deviceEpoch, key.revision};
    }

    inline RendererError MapFrameError(const FrameError &error)
    {
        const auto code = error.code == FrameErrorCode::DEVICE_LOST || error.cause.code == GpuErrorCode::DEVICE_LOST
                              ? RendererErrorCode::DEVICE_LOST
                          : error.code == FrameErrorCode::OUT_OF_MEMORY ? RendererErrorCode::OUT_OF_MEMORY
                                                                        : RendererErrorCode::INTERNAL_ERROR;
        return {code, (error.message.empty() ? "Renderer frame operation failed" : error.message) + " (frame=" +
                          std::to_string(static_cast<uint32_t>(error.code)) + ", native=" + std::to_string(error.cause.nativeCode) + ")"};
    }

    inline double ElapsedMs(RuntimeClock::time_point start, RuntimeClock::time_point end) noexcept
    {
        return std::chrono::duration<double, std::milli>(end - start).count();
    }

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

    struct RuntimeEvents {
        void Push(RendererEvent event)
        {
            std::lock_guard lock(mutex);
            if (const auto *resource = std::get_if<ResourceStateChanged>(&event)) {
                for (auto &pending : events) {
                    if (auto *old = std::get_if<ResourceStateChanged>(&pending); old && old->resource == resource->resource) {
                        pending = std::move(event);
                        return;
                    }
                }
            }
            if (std::holds_alternative<RendererStopped>(event)) {
                stoppedPublished = true;
            }
            events.push_back(std::move(event));
        }

        RendererInfo SnapshotInfo() const noexcept
        {
            RendererInfo result          = info;
            result.transientAliasingMode = static_cast<TransientAliasingMode>(aliasingModeActive.load(std::memory_order_acquire));
            return result;
        }

        std::mutex                mutex;
        std::deque<RendererEvent> events;
        RendererInfo              info;
        std::atomic_bool          failed               = false;
        bool                      stoppedPublished     = false;
        bool                      supportsGpuProfiling = false;
        std::atomic_bool          desiredGpuProfiling  = false;
        std::atomic_bool          gpuProfilingActive   = false;
        std::atomic<uint8_t>      desiredAliasingMode{static_cast<uint8_t>(TransientAliasingMode::OBJECT)};
        std::atomic<uint8_t>      aliasingModeActive{static_cast<uint8_t>(TransientAliasingMode::OBJECT)};
    };

    struct RuntimeOutput {
        CpuViewportState  cpu;
        ImagePtr          image;
        Image::Descriptor descriptor;
        bool              initialized = false;
    };

    // GPU work owns snapshots collected after ECS preparation and borrower drain.
    struct PreparedRenderFrame {
        FrameBuildInputs                                   inputs;
        FrozenResourceCatalog                              resources;
        std::vector<OutputSnapshot>                        outputs;
        std::vector<ViewportId>                            readbacks;
        std::map<uint32_t, std::shared_ptr<RuntimeOutput>> outputVersions;
        std::vector<PreparedMeshLayout>                    meshes;
        std::vector<PreparedMaterialTechniques>            materials;
        std::vector<FrameFeatureUse>                       features;
        std::vector<SceneExtensionUse>                     sceneExtensions;
        FrameCpuTelemetry                                  cpuTelemetry;
    };

    struct PendingReadback {
        ViewportId  viewport;
        Extent2D    extent;
        PixelFormat format;
        BufferPtr   buffer;
    };

    struct SubmittedFrame {
        uint64_t                            sequence = 0;
        std::vector<PendingReadback>        readbacks;
        std::vector<PendingImageStatistics> statistics;
        FrameCpuTelemetry                   cpuTelemetry;
    };

    struct EncodingFrame {
        uint64_t                                    sequence = 0;
        DeviceFrameLease                            lease;
        Uuid                                        upload;
        EncodingTicket                              ticket;
        std::vector<std::shared_ptr<RuntimeOutput>> offscreen;
        std::vector<PendingReadback>                readbacks;
        std::vector<FrameFeatureUse>                features;
        std::vector<PendingImageStatistics>         statistics;
        FrameCpuTelemetry                           cpuTelemetry;
        RuntimeClock::time_point                    dispatchTime;
    };

    struct FrameFeatureOwners {
        std::vector<FrameFeatureUse>   features;
        std::vector<SceneExtensionUse> extensions;
    };

    struct FrameGraphWork {
        FrameGraphBuilder                                           builder;
        OutputAcquireBatch                                          outputBatch;
        EncodingFrame                                               encoding;
        std::vector<PreparedGraphBuffer>                            localBuffers;
        std::vector<std::pair<RenderResourceKey, GraphImageHandle>> localImages;
        std::map<uint32_t, GraphImageHandle>                        renderedImages;
        std::shared_ptr<const FrameFeatureOwners>                   featureOwners;
    };

    struct RetirementRecord {
        CpuRetirement id;
        uint64_t      sequence = 0;
    };

} // namespace sky::aurora
