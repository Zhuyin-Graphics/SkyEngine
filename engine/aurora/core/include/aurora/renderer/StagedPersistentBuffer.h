#pragma once

#include <aurora/renderer/IRenderFeature.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <variant>

namespace sky::aurora {

    // GPU-local persistent buffer wrapper with lazy growth, single-upload-per-frame dedup, and discard rollback.
    class StagedPersistentBuffer {
    public:
        struct UploadDesc {
            BufferUsageFlags usage{};
            CopyBufferState  finalState    = CopyBufferState::SHADER_READ;
            uint64_t         minCapacity   = 0u;
            uint64_t         alignCapacity = 256u; // 0 or power-of-2 alignment
            bool             allowShrink   = false;
            const char      *debugName     = nullptr;
            const char      *copyLabel     = nullptr;
        };

        void MarkDirty() noexcept
        {
            dirty = true;
        }
        bool IsValid() const noexcept
        {
            return buffer.IsValid();
        }
        bool IsDirty() const noexcept
        {
            return dirty;
        }
        bool IsCommitted() const noexcept
        {
            return committed;
        }
        uint64_t Capacity() const noexcept
        {
            return buffer.IsValid() ? buffer.GetSize() : 0u;
        }
        uint64_t ValidBytes() const noexcept
        {
            return pendingUploadSeq.has_value() ? pendingValidBytes : committedValidBytes;
        }
        uint64_t ContentHash() const noexcept
        {
            return committedHash;
        }
        const FramePersistentBuffer &Buffer() const noexcept
        {
            return buffer;
        }

        // Allocates/grows GPU_ONLY storage lazily and uploads at most once per frame; commits only on OnFrameCommitted.
        std::variant<FrameError, GraphBufferHandle> EnsureUploaded(FrameGraphBuildContext    &context,
                                                                   std::span<const std::byte> data,
                                                                   const UploadDesc          &desc,
                                                                   uint64_t                   contentHash = 0u)
        {
            if (data.empty()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "StagedPersistentBuffer requires non-empty upload data"};
            }
            if (!desc.usage) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "StagedPersistentBuffer requires buffer usage flags"};
            }

            const uint64_t dataBytes   = static_cast<uint64_t>(data.size());
            uint64_t       neededBytes = std::max<uint64_t>(dataBytes, desc.minCapacity);
            if (desc.alignCapacity > 1u) {
                const uint64_t align = desc.alignCapacity;
                if ((align & (align - 1u)) == 0u) {
                    const uint64_t mask = align - 1u;
                    if (neededBytes > std::numeric_limits<uint64_t>::max() - mask) {
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "StagedPersistentBuffer aligned capacity overflow"};
                    }
                    neededBytes = (neededBytes + mask) & ~mask;
                } else {
                    const uint64_t rem = neededBytes % align;
                    if (rem != 0u) {
                        const uint64_t add = align - rem;
                        if (neededBytes > std::numeric_limits<uint64_t>::max() - add) {
                            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "StagedPersistentBuffer aligned capacity overflow"};
                        }
                        neededBytes += add;
                    }
                }
            }

            const BufferUsageFlags requiredUsage = desc.usage | BufferUsageFlagBit::TRANSFER_DST;
            const bool             usageMismatch = buffer.IsValid() && ((allocatedUsage & requiredUsage) != requiredUsage);
            const bool             needGrow      = !buffer.IsValid() || buffer.GetSize() < neededBytes;
            const bool             needShrink    = desc.allowShrink && buffer.IsValid() && buffer.GetSize() > neededBytes;
            const bool             needAlloc     = needGrow || usageMismatch || needShrink;

            FramePersistentBuffer candidateBuffer;
            bool                  reallocated = false;
            if (needAlloc) {
                Buffer::Descriptor bdesc{};
                bdesc.size      = neededBytes;
                bdesc.usage     = requiredUsage;
                bdesc.memory    = MemoryType::GPU_ONLY;
                bdesc.debugName = desc.debugName;
                auto created    = context.CreatePersistentBuffer(bdesc);
                if (const auto *err = std::get_if<FrameError>(&created)) {
                    return *err;
                }
                candidateBuffer = std::move(std::get<FramePersistentBuffer>(created));
                reallocated     = true;
            }

            const FramePersistentBuffer &activeBuffer = reallocated ? candidateBuffer : buffer;
            auto                         imported     = context.ImportPersistentBuffer(activeBuffer, desc.finalState);
            if (const auto *err = std::get_if<FrameError>(&imported)) {
                return *err;
            }
            const auto &imp = std::get<FrameImportedBuffer>(imported);

            const auto    &inputs        = context.GetInputs();
            const uint64_t frameSeq      = inputs.prepared ? inputs.prepared->packetSequence : 0u;
            const uint64_t graphId       = context.GetGraphId() != 0u ? context.GetGraphId() : imp.buffer.graph;
            const bool     seqMatches    = (frameSeq != 0u && pendingUploadSeq.has_value() && *pendingUploadSeq == frameSeq);
            const bool     graphMatches  = (graphId != 0u && uploadedGraphId == graphId);
            const bool     seqConflict   = (frameSeq != 0u && pendingUploadSeq.has_value() && *pendingUploadSeq != 0u && *pendingUploadSeq != frameSeq);
            const bool     graphConflict = (graphId != 0u && uploadedGraphId != 0u && uploadedGraphId != graphId);

            const bool samePendingFrame =
                !reallocated && pendingUploadSeq.has_value() && (seqMatches || graphMatches) && !seqConflict && !graphConflict;
            if (samePendingFrame && dataBytes == pendingValidBytes && (contentHash == 0u || contentHash == pendingContentHash)) {
                return imp.buffer;
            }

            const bool needUpload = reallocated || !imp.initialized || !committed || dirty || dataBytes != committedValidBytes ||
                                    (contentHash != 0u && contentHash != committedHash);
            if (needUpload) {
                auto uploaded = context.Upload(data, BufferUsageFlagBit::TRANSFER_SRC);
                if (const auto *err = std::get_if<FrameError>(&uploaded)) {
                    return *err;
                }
                const auto    &staging = std::get<RasterBufferRange>(uploaded);
                BufferCopyPass copy{};
                copy.source            = staging.buffer;
                copy.destination       = imp.buffer;
                copy.sourceOffset      = staging.offset;
                copy.destinationOffset = 0u;
                copy.size              = dataBytes;
                copy.sideEffect        = true;
                copy.profileLabel      = (desc.copyLabel != nullptr && *desc.copyLabel != '\0') ? desc.copyLabel : "staged.buffer.upload";
                if (const auto copied = context.Copy(std::move(copy)); std::holds_alternative<FrameError>(copied)) {
                    return std::get<FrameError>(copied);
                }

                if (reallocated) {
                    buffer              = std::move(candidateBuffer);
                    allocatedUsage      = requiredUsage;
                    committed           = false;
                    committedValidBytes = 0u;
                    committedHash       = 0u;
                }
                pendingUploadSeq   = frameSeq;
                pendingValidBytes  = dataBytes;
                pendingContentHash = contentHash;
                uploadedGraphId    = graphId;
                dirty              = true;
            }

            return imp.buffer;
        }

        // Imports an already-allocated persistent buffer without uploading (returns INVALID_STATE if !IsValid()).
        std::variant<FrameError, GraphBufferHandle> ImportExisting(FrameGraphBuildContext &context,
                                                                   CopyBufferState         finalState = CopyBufferState::SHADER_READ) const
        {
            if (!buffer.IsValid()) {
                return FrameError{FrameErrorCode::INVALID_STATE, "StagedPersistentBuffer has no allocated buffer"};
            }
            auto imported = context.ImportPersistentBuffer(buffer, finalState);
            if (const auto *err = std::get_if<FrameError>(&imported)) {
                return *err;
            }
            return std::get<FrameImportedBuffer>(imported).buffer;
        }

        void OnFrameCommitted(uint64_t sequence) noexcept
        {
            if (pendingUploadSeq.has_value() && (*pendingUploadSeq == 0u || sequence >= *pendingUploadSeq)) {
                committed           = true;
                dirty               = false;
                committedValidBytes = pendingValidBytes;
                committedHash       = pendingContentHash;
                pendingUploadSeq.reset();
                uploadedGraphId = 0u;
            }
        }

        void OnFrameDiscarded(uint64_t sequence) noexcept
        {
            if (pendingUploadSeq.has_value() && (*pendingUploadSeq == 0u || sequence == *pendingUploadSeq)) {
                pendingUploadSeq.reset();
                uploadedGraphId = 0u;
                dirty           = true;
            }
        }

        void Reset() noexcept
        {
            buffer              = {};
            allocatedUsage      = {};
            dirty               = true;
            committed           = false;
            committedValidBytes = 0u;
            committedHash       = 0u;
            pendingUploadSeq.reset();
            pendingValidBytes  = 0u;
            pendingContentHash = 0u;
            uploadedGraphId    = 0u;
        }

    private:
        FramePersistentBuffer   buffer;
        BufferUsageFlags        allocatedUsage{};
        bool                    dirty               = true;
        bool                    committed           = false;
        uint64_t                committedValidBytes = 0u;
        uint64_t                committedHash       = 0u;
        std::optional<uint64_t> pendingUploadSeq;
        uint64_t                pendingValidBytes  = 0u;
        uint64_t                pendingContentHash = 0u;
        uint64_t                uploadedGraphId    = 0u;
    };

} // namespace sky::aurora
