#pragma once

#include <aurora/rhi/Core.h>
#include <aurora/rhi/SubmissionResult.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    // Generational frame slot leased from an IFrameContext.
    struct BackendFrameSlot {
        uint32_t slot       = UINT32_MAX;
        uint64_t generation = 0;

        constexpr bool IsValid() const noexcept
        {
            return slot != UINT32_MAX && generation != 0;
        }

        bool operator==(const BackendFrameSlot &) const = default;
    };

    struct CompiledFrameIdentity {
        BackendFrameSlot slot;
        uint64_t         graphId                                         = 0;
        uint64_t         planId                                          = 0;
        bool             operator==(const CompiledFrameIdentity &) const = default;
    };

    struct EncodingTicket {
        CompiledFrameIdentity frame;
        uint64_t              sessionId                                = 0;
        bool                  operator==(const EncodingTicket &) const = default;
    };

    struct SubmissionToken {
        BackendFrameSlot slot;
        uint64_t         serial                                    = 0;
        bool             operator==(const SubmissionToken &) const = default;
    };

    enum class FrameErrorCode : uint8_t {
        UNSUPPORTED,
        INVALID_ARGUMENT,
        WRONG_CONTEXT,
        STALE_LEASE,
        INVALID_STATE,
        OUT_OF_MEMORY,
        COMPILE_FAILED,
        ENCODE_FAILED,
        SUBMIT_REJECTED,
        DEVICE_LOST
    };

    struct FrameError {
        FrameErrorCode code = FrameErrorCode::INVALID_STATE;
        std::string    message;
        GpuError       cause;
    };

    enum class TransientAliasingMode : uint8_t {
        OBJECT = 0,
        HEAP,
        END
    };

    inline bool IsValidTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        return static_cast<uint8_t>(mode) < static_cast<uint8_t>(TransientAliasingMode::END);
    }

    struct FrameGpuInterval {
        uint32_t    pass = 0;
        std::string label;
        double      milliseconds = 0;
    };
    struct FrameGpuProfile {
        double                        totalMilliseconds  = 0;
        uint64_t                      transientPoolBytes = 0;
        uint64_t                      queryBytes         = 0;
        std::vector<FrameGpuInterval> intervals;
    };
    using FrameGpuProfileResult = std::variant<std::monostate, FrameError, FrameGpuProfile>;

    struct FrameGraphTelemetry {
        uint32_t              totalPasses             = 0;
        uint32_t              livePasses              = 0;
        uint32_t              culledPasses            = 0;
        uint32_t              rasterPasses            = 0;
        uint32_t              computePasses           = 0;
        uint32_t              copyPasses              = 0;
        uint32_t              clearPasses             = 0;
        uint32_t              drawCalls               = 0;
        uint32_t              computeDispatches       = 0;
        uint32_t              barriers                = 0;
        uint32_t              prepareWorkers          = 1;
        uint32_t              encodeWorkers           = 1;
        uint32_t              prepareChunks           = 0;
        bool                  prepareSerialFallback   = false;
        uint32_t              encodeTasks             = 0;
        uint32_t              encodeBatches           = 0;
        bool                  encodeSerialFallback    = false;
        double                applyMs                 = 0;
        double                prepareMs               = 0;
        double                buildGraphMs            = 0;
        double                compileMs               = 0;
        double                encodeWaitMs            = 0;
        double                submitMs                = 0;
        double                totalCpuMs              = 0;
        TransientAliasingMode aliasingMode            = TransientAliasingMode::OBJECT;
        uint64_t              transientLogicalBytes   = 0;
        uint64_t              transientPhysicalBytes  = 0;
        uint32_t              transientHeapBlocks     = 0;
        uint32_t              transientObjectAliases  = 0;
        uint32_t              transientHeapAliases    = 0;
        uint64_t              transientEvictions      = 0;
        uint32_t              uploadPages             = 0;
        uint32_t              uploadCopyPasses        = 0;
        uint64_t              uploadBytes             = 0;
        uint64_t              psoHits                 = 0;
        uint64_t              psoMisses               = 0;
        uint64_t              renderPassHits          = 0;
        uint64_t              renderPassMisses        = 0;
        uint64_t              framebufferHits         = 0;
        uint64_t              framebufferMisses       = 0;
        uint32_t              framebufferEntries      = 0;
        uint32_t              resourceDescriptorsUsed = 0;
        uint32_t              samplerDescriptorsUsed  = 0;
        uint32_t              descriptorSetsUsed      = 0;
        uint32_t              mergedRenderPasses      = 0;
        uint32_t              mergedSubpasses         = 0;
        uint32_t              memorylessImages        = 0;
        uint64_t              memorylessSavedBytes    = 0;
        uint32_t              elidedStoreOps          = 0;
        uint32_t              nativeObjectsCreated    = 0;
        uint64_t              uploadPayloadBytes      = 0;
        uint64_t              uploadCopyBytes         = 0;
        uint64_t              ringHighWaterBytes      = 0;
        uint64_t              bindingGroupCacheHits   = 0;
        uint64_t              bindingGroupCacheMisses = 0;
    };

    struct FrameBusy {};
    struct FramePending {};
    struct FrameOperationComplete {};
    using FrameOperationResult   = std::variant<FrameError, FrameOperationComplete>;
    using BeginBackendSlotResult = std::variant<FrameError, FrameBusy, BackendFrameSlot>;

    // Values are append-only: existing copy/raster validation ranges stay stable.
    enum class CopyBufferState : uint8_t {
        COMMON,
        HOST_WRITE,
        COPY_SOURCE,
        COPY_DESTINATION,
        HOST_READ,
        RASTER_READ,
        SHADER_READ,
        UNORDERED_ACCESS,
        END
    };

    constexpr bool IsValidFrameBufferState(CopyBufferState state) noexcept
    {
        return state < CopyBufferState::END;
    }

    constexpr uint32_t MAX_FRAME_IMAGE_SUBRESOURCES = 65536;

    struct ImageContentSpan {
        uint64_t begin = 0, end = 0;
        bool     operator==(const ImageContentSpan &) const = default;
    };
    using ImageContentSnapshot = std::shared_ptr<const std::vector<ImageContentSpan>>;

    struct ImageBoundaryState {
        ImageBoundaryState(ImageLayout layout = ImageLayout::UNDEFINED) : layouts(layout)
        {
        }
        explicit ImageBoundaryState(std::vector<ImageLayout> values) : layouts(std::move(values))
        {
        }
        // Validate against the descriptor before indexing; explicit tables use layer * mipLevels + mip.
        ImageLayout At(uint32_t subresource) const
        {
            const auto *uniform = std::get_if<ImageLayout>(&layouts);
            return uniform ? *uniform : std::get<std::vector<ImageLayout>>(layouts)[subresource];
        }
        bool                                                operator==(const ImageBoundaryState &) const noexcept;
        std::variant<ImageLayout, std::vector<ImageLayout>> layouts;
    };
    std::optional<FrameError> ValidateImageBoundaryState(const ImageBoundaryState &, uint64_t subresourceCount, bool final = false) noexcept;

    // Native passes, bindings, CPU encode tasks and GPU submission order remain backend-owned.
    class BackendCompiledFrame {
    public:
        virtual ~BackendCompiledFrame()                            = default;
        virtual CompiledFrameIdentity GetIdentity() const noexcept = 0;
        const void                   *GetOwnerToken() const noexcept
        {
            return ownerToken;
        }
        void SetOwnerToken(const void *token) noexcept
        {
            ownerToken = token;
        }

    private:
        const void *ownerToken = nullptr;
    };

    class FrozenFrameGraph;
    struct FrameGraphReceipt {
        std::shared_ptr<const FrozenFrameGraph> graph;
        std::vector<uint32_t>                   passes;
    };
    class RecordedFrame {
    public:
        virtual ~RecordedFrame()                                   = default;
        virtual CompiledFrameIdentity GetIdentity() const noexcept = 0;
        // Issued only after every live pass and final transition has been recorded successfully.
        virtual const FrameGraphReceipt *GetGraphReceipt() const noexcept
        {
            return nullptr;
        }
        const void *GetOwnerToken() const noexcept
        {
            return ownerToken;
        }
        void SetOwnerToken(const void *token) noexcept
        {
            ownerToken = token;
        }

    private:
        const void *ownerToken = nullptr;
    };

    struct FrameNoWork {};
    using FrameCompileResult  = std::variant<FrameError, FrameNoWork, std::unique_ptr<BackendCompiledFrame>>;
    using FrameDispatchResult = std::variant<FrameError, EncodingTicket>;
    struct EncodingFailed {
        FrameError error;
    }; // all kernels/borrowers drained
    struct EncodingCancelled {}; // all kernels/borrowers drained
    using FrameCollectResult = std::variant<FrameError, FramePending, EncodingFailed, EncodingCancelled, std::unique_ptr<RecordedFrame>>;

    struct SubmissionAccepted {
        SubmissionToken token;
    };
    struct SubmissionRejected {
        FrameError error;
    }; // definitely no GPU enqueue
    using FrameSubmitResult = std::variant<SubmissionRejected, SubmissionAccepted>;

    enum class FrameCompletionStatus : uint8_t { COMPLETE, DEVICE_LOST, FAILED };
    struct FrameCompletion {
        SubmissionToken       token;
        FrameCompletionStatus status = FrameCompletionStatus::FAILED;
        FrameError            error; // meaningful unless COMPLETE
        FrameGpuProfileResult gpuProfile;
        FrameGraphTelemetry   telemetry;
    };

} // namespace sky::aurora
