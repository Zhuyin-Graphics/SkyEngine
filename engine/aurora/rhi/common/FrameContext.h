#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/DirectFrameContext.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/Device.h>

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace sky::aurora {

    // Read results only after all workers have completed; preserve the first error at the highest priority.
    FrameError *FindEncodingFailure(std::span<std::optional<FrameError>> errors) noexcept;

    class FrameGpuProfileReader {
    public:
        virtual ~FrameGpuProfileReader() = default;
        // Called once after the submission fence signals, before recording resources are released.
        virtual FrameGpuProfileResult Read() const = 0;
    };

    // Safely wraps either an owned RefObject ImagePtr or a non-owning SwapChain Image* pinned to its owner.
    struct FrameImageBacking {
        ImagePtr                    owned;
        Image                      *borrowed = nullptr;
        std::shared_ptr<const void> pin;

        FrameImageBacking() = default;
        FrameImageBacking(ImagePtr image) noexcept : owned(std::move(image))
        {
        }
        FrameImageBacking(Image *image, std::shared_ptr<const void> owner) noexcept : borrowed(image), pin(std::move(owner))
        {
        }

        Image *Get() const noexcept
        {
            return owned ? owned.Get() : borrowed;
        }
        bool IsBorrowed() const noexcept
        {
            return !owned && borrowed != nullptr;
        }
        explicit operator bool() const noexcept
        {
            return Get() != nullptr;
        }
        Image *operator->() const noexcept
        {
            return Get();
        }
    };

    // Resolved native RHI objects for one compiled FrozenFrameGraph.
    struct ResolvedFrameGraphHandles {
        std::vector<BufferPtr>                                                             buffers;
        std::vector<FrameImageBacking>                                                     images;
        std::unordered_map<ShaderHandle, ShaderPtr, BackendHandleHash<ShaderHandleTag>>    shaders;
        std::unordered_map<SamplerHandle, SamplerPtr, BackendHandleHash<SamplerHandleTag>> samplers;
        std::vector<std::shared_ptr<const void>>                                           pins;

        Shader *FindShader(ShaderHandle handle) const noexcept
        {
            const auto it = shaders.find(handle);
            return it == shaders.end() ? nullptr : it->second.Get();
        }

        Sampler *FindSampler(SamplerHandle handle) const noexcept
        {
            const auto it = samplers.find(handle);
            return it == samplers.end() ? nullptr : it->second.Get();
        }
    };

    struct FrameRecordingInputs {
        FrameGraphReceipt                            receipt;
        std::vector<CommandBuffer *>                 commands;
        std::vector<SemaphoreSubmitInfo>             waits;
        std::vector<SemaphoreSubmitInfo>             signals;
        std::vector<CounterPtr<RefObject>>           resources;
        std::shared_ptr<const void>                  payload;
        std::shared_ptr<const FrameGpuProfileReader> profile;
        FrameGraphTelemetry                          telemetry;
        std::function<void()>                        onAccepted;
        std::function<void()>                        onIndeterminate;
    };
    using CommandAllocationResult = std::variant<FrameError, CommandBuffer *>;
    using FrameRecordResult       = std::variant<FrameError, std::unique_ptr<RecordedFrame>>;

    // Checked linear ranges have no frame counter; the owner resets them only after slot retirement.
    std::optional<uint64_t> FrameRangeOffset(uint64_t cursor, uint64_t capacity, uint64_t size, uint64_t alignment) noexcept;

    struct FrameResourceBindings;
    struct FrameTransientPoolStats;
    struct FrameStateChanges;
    void PopulateCommonFrameGraphTelemetry(const FrozenFrameGraph        &graph,
                                           std::span<const uint32_t>      livePasses,
                                           const FrameResourceBindings   &bindings,
                                           const FrameTransientPoolStats &poolStats,
                                           FrameGraphTelemetry           &out) noexcept;

    struct FramePlanLease {
        CompiledFrameIdentity                    identity;
        std::shared_ptr<const uint8_t>           borrower;
        std::shared_ptr<const FrameStateChanges> states;
    };

    struct BackendCompilePlan {
        std::unique_ptr<BackendCompiledFrame> plan;
        const FrozenFrameGraph               *graph     = nullptr;
        const FrameResourceBindings          *resources = nullptr;
        std::span<const ImageContentSnapshot> imageContents;
        FramePlanLease                       *reservation = nullptr;
    };
    using BackendCompileResult = std::variant<FrameError, FrameNoWork, BackendCompilePlan>;

    // Standalone fence-ring context for direct (non-RDG) submission; waits for GPU idle on teardown.
    DirectFrameContext *CreateRingDirectFrameContext(Device                           *device,
                                                     const DirectFrameContextInitInfo &info,
                                                     std::function<void(uint32_t)>     onBeginSlot = {}) noexcept;

} // namespace sky::aurora
