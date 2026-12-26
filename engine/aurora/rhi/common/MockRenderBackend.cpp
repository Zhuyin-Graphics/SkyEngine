#include <common/MockRenderBackend.h>

#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/BackendValidationUtils.h>
#include <common/FrameEncodingDispatcher.h>
#include <common/RhiRenderBackendBase.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace sky::aurora {

    namespace {

        struct MockImageSubresourceLayout {
            uint64_t offset      = 0;
            uint64_t rowBytes    = 0;
            uint64_t rowCount    = 0;
            uint32_t width       = 0;
            uint32_t height      = 0;
            uint32_t depth       = 0;
            uint32_t blockWidth  = 1;
            uint32_t blockHeight = 1;
            uint32_t blockSize   = 0;
        };

        bool ComputeImageSubresourceLayout(const BackendImageDesc     &desc,
                                           uint32_t                    mip,
                                           uint32_t                    layer,
                                           MockImageSubresourceLayout &out) noexcept
        {
            const auto    &fmt = GetImageFormatInfo(desc.format);
            const uint32_t bw  = std::max(1u, fmt.blockWidth);
            const uint32_t bh  = std::max(1u, fmt.blockHeight);
            if (!fmt.blockSize || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers ||
                mip >= desc.mipLevels || layer >= desc.arrayLayers) {
                return false;
            }
            uint64_t offset = 0u;
            for (uint32_t m = 0; m <= mip; ++m) {
                const uint32_t w          = std::max(1u, desc.extent.width >> m);
                const uint32_t h          = std::max(1u, desc.extent.height >> m);
                const uint32_t d          = std::max(1u, desc.extent.depth >> m);
                const uint64_t bx         = (static_cast<uint64_t>(w) + bw - 1u) / bw;
                const uint64_t by         = (static_cast<uint64_t>(h) + bh - 1u) / bh;
                const uint64_t rowBytes   = bx * fmt.blockSize;
                const uint64_t layerBytes = rowBytes * by * d;
                if (m < mip) {
                    offset += layerBytes * desc.arrayLayers;
                } else {
                    out.offset      = offset + layerBytes * layer;
                    out.rowBytes    = rowBytes;
                    out.rowCount    = by;
                    out.width       = w;
                    out.height      = h;
                    out.depth       = d;
                    out.blockWidth  = bw;
                    out.blockHeight = bh;
                    out.blockSize   = fmt.blockSize;
                }
            }
            return true;
        }

        uint64_t ComputeImageStorageBytes(const BackendImageDesc &desc) noexcept
        {
            const auto    &fmt = GetImageFormatInfo(desc.format);
            const uint32_t bw  = std::max(1u, fmt.blockWidth);
            const uint32_t bh  = std::max(1u, fmt.blockHeight);
            if (!fmt.blockSize || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers) {
                return 0u;
            }
            uint64_t total = 0u;
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
                const uint64_t w          = std::max(1u, desc.extent.width >> mip);
                const uint64_t h          = std::max(1u, desc.extent.height >> mip);
                const uint64_t d          = std::max(1u, desc.extent.depth >> mip);
                const uint64_t bx         = (w + bw - 1u) / bw;
                const uint64_t by         = (h + bh - 1u) / bh;
                const uint64_t layerBytes = bx * by * d * fmt.blockSize;
                total += layerBytes * desc.arrayLayers;
            }
            return total;
        }

        constexpr uint64_t kMockUploadRingBaseAlignment = 4096u;

        uint64_t ComputeAlignedBaseOffset(const uint8_t *rawBase, uint64_t alignment) noexcept
        {
            const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(rawBase);
            const uintptr_t mask    = static_cast<uintptr_t>(alignment - 1u);
            if (rawAddr > std::numeric_limits<uintptr_t>::max() - mask) {
                return 0u;
            }
            const uintptr_t alignedAddr = (rawAddr + mask) & ~mask;
            return static_cast<uint64_t>(alignedAddr - rawAddr);
        }

        std::optional<FrameError> ExtractImageReadbackSlice(const BackendImageDesc     &desc,
                                                            const std::vector<uint8_t> &storage,
                                                            const ReadbackRequest      &req,
                                                            bool                        requireTransferSrc,
                                                            uint64_t                    maxPayloadBytes,
                                                            std::vector<uint8_t>       &outPayload)
        {
            if (requireTransferSrc && !desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback requires TRANSFER_SRC usage"};
            }
            const uint32_t mip    = req.subRange.baseLevel;
            const uint32_t layer  = req.subRange.baseLayer;
            const uint32_t levels = req.subRange.levels ? req.subRange.levels : 1u;
            const uint32_t layers = req.subRange.layers ? req.subRange.layers : 1u;
            if (levels != 1u || layers != 1u || mip >= desc.mipLevels || layer >= desc.arrayLayers) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback requires a single valid mip and array layer"};
            }

            MockImageSubresourceLayout sub{};
            if (!ComputeImageSubresourceLayout(desc, mip, layer, sub)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid image readback subresource layout"};
            }

            Extent3D ext = req.extent;
            if (!ext.width && !ext.height && !ext.depth) {
                ext = {sub.width, sub.height, sub.depth};
            }
            if (!ext.width || !ext.height || !ext.depth || ext.width > sub.width || ext.height > sub.height || ext.depth > sub.depth) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback extent exceeds mip bounds"};
            }

            const uint64_t bx       = (static_cast<uint64_t>(ext.width) + sub.blockWidth - 1u) / sub.blockWidth;
            const uint64_t by       = (static_cast<uint64_t>(ext.height) + sub.blockHeight - 1u) / sub.blockHeight;
            uint64_t       tightRow = 0u;
            if (!CheckedMulU64(bx, sub.blockSize, tightRow)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback row size overflow"};
            }
            const uint64_t rowAlign = LcmU64(256u, sub.blockSize);
            if (rowAlign == 0u || rowAlign == UINT64_MAX) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback row alignment overflow"};
            }
            const uint64_t alignedRow = AlignUpU64(tightRow, rowAlign);
            uint64_t       totalRows  = 0u;
            uint64_t       totalBytes = 0u;
            uint64_t       staged     = 0u;
            if (alignedRow == UINT64_MAX || !CheckedMulU64(by, ext.depth, totalRows) ||
                !CheckedMulU64(tightRow, totalRows, totalBytes) || !CheckedMulU64(alignedRow, totalRows, staged)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback byte size overflow"};
            }

            const size_t outBytes = static_cast<size_t>(std::min<uint64_t>(totalBytes, maxPayloadBytes));
            outPayload.assign(outBytes, 0u);
            for (uint32_t z = 0; z < ext.depth; ++z) {
                for (uint64_t row = 0; row < by; ++row) {
                    const uint64_t dstOff = (static_cast<uint64_t>(z) * by + row) * tightRow;
                    const uint64_t srcOff = sub.offset + (static_cast<uint64_t>(z) * sub.rowCount + row) * sub.rowBytes;
                    if (dstOff >= outPayload.size() || srcOff >= storage.size()) {
                        continue;
                    }
                    const size_t copyLen = static_cast<size_t>(std::min<uint64_t>({tightRow, outPayload.size() - dstOff, storage.size() - srcOff}));
                    std::memcpy(outPayload.data() + dstOff, storage.data() + srcOff, copyLen);
                }
            }
            return std::nullopt;
        }

        bool IsDepthResolveModeSupported(DepthResolveMode mode, uint8_t mask) noexcept
        {
            if (mask == 0u) {
                return true;
            }
            switch (mode) {
            case DepthResolveMode::MINIMUM: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM)) != 0u;
            case DepthResolveMode::MAXIMUM: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM)) != 0u;
            case DepthResolveMode::UNDEFINED: return (mask & static_cast<uint8_t>(DepthResolveModeFlagBit::SAMPLE_ZERO)) != 0u;
            case DepthResolveMode::END: break;
            }
            return false;
        }

        void NormalizeMockReflection(ShaderReflection &r, std::span<const ShaderStageArtifactPtr> stages)
        {
            if (r.protocolVersion == 0u) {
                r.protocolVersion = ShaderReflection::kProtocolVersion;
            }
            if (r.kind == ShaderReflectionKind::DECLARATION) {
                r.kind = ShaderReflectionKind::PROGRAM;
            }
            r.complete = true;
            if (!r.stages) {
                for (const auto &stage : stages) {
                    if (stage) {
                        r.stages |= stage->identity.stage;
                    }
                }
                for (const auto &res : r.resources) {
                    r.stages |= res.stages;
                }
                for (const auto &decl : r.declarations) {
                    r.stages |= decl.stages;
                }
                for (const auto &pc : r.pushConstants) {
                    r.stages |= pc.stageFlags;
                }
                if (!r.stages) {
                    r.stages = stages.size() == 1 ? ShaderStageFlags(ShaderStageFlagBit::CS)
                                                  : ShaderStageFlags(ShaderStageFlagBit::VS | ShaderStageFlagBit::FS);
                }
            }
            for (auto &res : r.resources) {
                if (!res.stages) {
                    res.stages = r.stages;
                } else {
                    r.stages |= res.stages;
                }
            }
            for (const auto &pc : r.pushConstants) {
                r.stages |= pc.stageFlags;
            }
            if (r.declarations.empty() && !r.resources.empty()) {
                for (auto &res : r.resources) {
                    if (res.declarationOwner.empty()) {
                        res.declarationOwner = "mock";
                    }
                }
                r.declarations = r.resources;
            } else {
                for (auto &res : r.resources) {
                    auto decl = std::find_if(r.declarations.begin(), r.declarations.end(),
                                             [&](const auto &d) { return d.set == res.set && d.binding == res.binding; });
                    if (res.declarationOwner.empty()) {
                        res.declarationOwner = (decl != r.declarations.end() && !decl->declarationOwner.empty()) ? decl->declarationOwner : "mock";
                    }
                    if (decl != r.declarations.end() && decl->declarationOwner.empty()) {
                        decl->declarationOwner = res.declarationOwner;
                    }
                }
                for (auto &decl : r.declarations) {
                    if (decl.declarationOwner.empty()) {
                        decl.declarationOwner = "mock";
                    }
                }
            }
            if (r.declaredBlocks.empty() && !r.blocks.empty()) {
                r.declaredBlocks = r.blocks;
            } else if (r.blocks.empty() && !r.declaredBlocks.empty()) {
                for (const auto &block : r.declaredBlocks) {
                    const bool active = std::any_of(r.resources.begin(), r.resources.end(), [&](const auto &res) {
                        return res.set == block.set && res.binding == block.binding;
                    });
                    if (active) {
                        r.blocks.push_back(block);
                    }
                }
            }
            if (r.bindingModel == ShaderBindingModel::UNKNOWN) {
                r.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
            }
            if (r.nativeBindings.empty() && !r.resources.empty()) {
                constexpr ShaderStageFlagBit kStages[] = {ShaderStageFlagBit::VS, ShaderStageFlagBit::FS, ShaderStageFlagBit::CS,
                                                          ShaderStageFlagBit::TAS, ShaderStageFlagBit::MS};
                std::map<std::tuple<ShaderStageFlagBit, ShaderNativeCategory, uint32_t>, uint32_t> nextIndex;
                for (const auto &res : r.resources) {
                    const bool uniform = res.type == ShaderResourceType::UNIFORM_BUFFER || res.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                    const bool buffer  = uniform || res.type == ShaderResourceType::STORAGE_BUFFER ||
                                         res.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                    ShaderNativeCategory cat = ShaderNativeCategory::DESCRIPTOR;
                    uint32_t             spc = res.set;
                    if (r.bindingModel == ShaderBindingModel::D3D12_REGISTERS) {
                        cat = uniform                                        ? ShaderNativeCategory::CBV
                              : res.type == ShaderResourceType::SAMPLER      ? ShaderNativeCategory::SAMPLER
                              : (res.type == ShaderResourceType::STORAGE_IMAGE || res.access == ShaderResourceAccess::READ_WRITE)
                                  ? ShaderNativeCategory::UAV
                                  : ShaderNativeCategory::SRV;
                    } else if (r.bindingModel == ShaderBindingModel::METAL_DIRECT_ARGUMENTS) {
                        cat = buffer                                             ? ShaderNativeCategory::METAL_BUFFER
                              : res.type == ShaderResourceType::SAMPLER          ? ShaderNativeCategory::METAL_SAMPLER
                              : res.type == ShaderResourceType::INPUT_ATTACHMENT ? ShaderNativeCategory::METAL_COLOR_ATTACHMENT
                                                                                 : ShaderNativeCategory::METAL_TEXTURE;
                        spc = 0;
                    }
                    for (const auto st : kStages) {
                        if (!res.stages.TestBit(st)) {
                            continue;
                        }
                        uint32_t idx = res.binding;
                        if (cat == ShaderNativeCategory::METAL_COLOR_ATTACHMENT) {
                            idx = res.inputAttachmentIndex;
                        } else if (cat != ShaderNativeCategory::DESCRIPTOR) {
                            auto &cursor = nextIndex[{st, cat, spc}];
                            idx          = cursor;
                            cursor += std::max(1u, res.count);
                        }
                        r.nativeBindings.push_back({res.set, res.binding, st, idx, cat, spc, res.count});
                    }
                }
            }
        }

        FrameGraphTelemetry BuildMockTelemetry(const FrozenFrameGraph   &graph,
                                               const FrameGraphAnalysis &analysis,
                                               TransientAliasingMode     aliasingMode,
                                               uint32_t                  encodeWorkers) noexcept
        {
            FrameGraphTelemetry out{};
            const auto         &passes = graph.GetData().passes;
            out.totalPasses            = static_cast<uint32_t>(passes.size());
            out.livePasses             = static_cast<uint32_t>(analysis.livePasses.size());
            out.culledPasses           = out.totalPasses >= out.livePasses ? out.totalPasses - out.livePasses : 0u;
            out.aliasingMode           = aliasingMode;
            out.encodeWorkers          = std::max(1u, encodeWorkers);
            for (const uint32_t idx : analysis.livePasses) {
                if (idx >= passes.size()) {
                    continue;
                }
                const auto &pass = passes[idx];
                if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                    ++out.rasterPasses;
                    out.drawCalls += static_cast<uint32_t>(raster->draws.size());
                } else if (std::holds_alternative<FrameComputePass>(pass)) {
                    ++out.computePasses;
                    ++out.computeDispatches;
                } else if (std::holds_alternative<BufferCopyPass>(pass) || std::holds_alternative<BufferImageCopyPass>(pass)) {
                    ++out.copyPasses;
                } else if (std::holds_alternative<ClearImagePass>(pass)) {
                    ++out.clearPasses;
                }
            }
            return out;
        }

        class MockCompiledFrame final : public BackendCompiledFrame {
        public:
            CompiledFrameIdentity GetIdentity() const noexcept override
            {
                return identity;
            }
            CompiledFrameIdentity                   identity;
            std::shared_ptr<const FrozenFrameGraph> graph;
            FrameGraphAnalysis                      analysis;
            std::shared_ptr<const uint8_t>          borrower;
            std::shared_ptr<const void>             stateChanges;
            uint64_t                                bindingGroupHits   = 0;
            uint64_t                                bindingGroupMisses = 0;
            uint32_t                                nativeCreated      = 0;
            uint32_t                                transientDescsUsed = 0;
        };

        class MockRecordedFrame final : public RecordedFrame {
        public:
            CompiledFrameIdentity GetIdentity() const noexcept override
            {
                return identity;
            }
            const FrameGraphReceipt *GetGraphReceipt() const noexcept override
            {
                return hasReceipt ? &receipt : nullptr;
            }
            CompiledFrameIdentity          identity;
            FrameGraphReceipt              receipt;
            bool                           hasReceipt = false;
            std::shared_ptr<const uint8_t> borrower;
            std::shared_ptr<const void>    stateChanges;
            FrameGraphTelemetry            telemetry;
        };

        enum class MockTicketState : uint8_t {
            BEGUN = 0,
            SUBMITTED,
            DISCARDED,
            GPU_COMPLETE,
        };

        struct MockTimelineTicket {
            uint64_t        value = 0;
            MockTicketState state = MockTicketState::BEGUN;
        };

        struct MockLanePool {
            uint64_t poolGeneration = 0;
            uint32_t encodedItems   = 0;
            uint32_t workerIndex    = 0;
        };

        struct MockContextUploadSpan {
            uint64_t startOffset   = 0;
            uint64_t endOffset     = 0;
            uint64_t timelineValue = 0;
        };

        constexpr uint64_t kMaxMockLocalSlotGeneration = (1ull << 48u) - 1u;

        constexpr uint64_t PackMockSlotGeneration(uint16_t contextTag, uint64_t localGen) noexcept
        {
            return (static_cast<uint64_t>(contextTag) << 48u) | (localGen & kMaxMockLocalSlotGeneration);
        }

    } // namespace

    // Production-faithful single-owner, lock-free MockFrameContext implementing IFrameContext.
    class MockRenderBackend::MockFrameContext final : public IFrameContext {
    public:
        struct ParallelEncodeBatch : FrameEncodingBatch<MockCompiledFrame, uint32_t, int> {
            std::vector<uint32_t>                                              parallelPassIndices;
            uint32_t                                                           slotIndex = 0;
            TransientAliasingMode                                              aliasing  = TransientAliasingMode::HEAP;
            std::shared_ptr<std::vector<ParallelLane<MockLanePool, uint32_t>>> lanesPin;
            std::optional<FrameError>                                          injectedError;
        };

        MockFrameContext(MockRenderBackend &backendIn, TimelineId timelineIn, const FrameContextInit &initIn) noexcept
            : backend(backendIn)
            , timelineId(timelineIn)
            , contextTag(AllocateFrameContextTag())
            , initInfo(initIn)
            , gpuProfiling(initIn.gpuProfiling)
        {
            if (initInfo.inflightFrames == 0u) {
                initInfo.inflightFrames = 1u;
            }
            if (initInfo.maxRecordingsPerSlot == 0u) {
                initInfo.maxRecordingsPerSlot = 1u;
            }
            slots.resize(initInfo.inflightFrames);

            // Pre-allocate persistent upload ring so steady-state frames incur zero native allocations.
            const uint64_t initialRing = std::min<uint64_t>(initInfo.uploadRingBytes, initInfo.maxUploadBytes);
            uploadRingMaxCapacity      = initInfo.maxUploadBytes;
            (void)AllocateContextUploadRing(initialRing, /*countAsNativeCreate=*/false);

            // Initialize default single coordinator lane.
            RebuildLanes(0u, 0u);

            // Register completion control hooks with MockRenderBackend.
            auto sharedState = shared;
            backend.RegisterContextCallbacks(ContextRegistryEntry{
                timelineId,
                [sharedState](uint64_t val) { sharedState->CompleteGpuUpTo(val); },
                [sharedState]() noexcept { return sharedState->lastSubmittedValue.load(std::memory_order_acquire); },
                [sharedState]() { sharedState->OnDeviceLost(); },
            });
        }

        ~MockFrameContext() override
        {
            DrainAllContextJobs();
            WaitIdle();
            backend.UnregisterContext(timelineId);

            // Release persistent upload ring backing buffer.
            if (uploadRingHandle.IsValid()) {
                (void)backend.buffers.Take(uploadRingHandle);
                uploadRingHandle = {};
            }
            uploadRingStorage.reset();
            {
                std::lock_guard lock(shared->notifyMutex);
                shared->completionNotify = {};
            }
        }

        BeginBackendSlotResult BeginSlot() noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }

            ReclaimUploadRing();

            for (uint32_t offset = 0; offset < slots.size(); ++offset) {
                const uint32_t idx = (slotCursor + offset) % static_cast<uint32_t>(slots.size());
                auto          &s   = slots[idx];
                if (s.phase != SlotPhase::IDLE || s.localGeneration == kMaxMockLocalSlotGeneration) {
                    continue;
                }
                const uint64_t val = backend.timelines.AllocateValue(timelineId);
                if (val == 0u) {
                    return FrameError{FrameErrorCode::INVALID_STATE, "Failed to allocate context timeline value"};
                }
                shared->RecordBegun(val);
                ++s.localGeneration;
                s.generation           = PackMockSlotGeneration(contextTag, s.localGeneration);
                s.timelineValue        = val;
                s.phase                = SlotPhase::RECORDING;
                s.issuedPlan           = nullptr;
                s.issuedIdentity       = {};
                s.issuedRecording      = nullptr;
                s.ticket.reset();
                s.parallelBatch.reset();
                s.encoded              = FramePending{};
                s.encodeCancelled      = false;
                s.reported             = false;
                s.slotNativeCreated    = 0u;
                s.slotUploadPayload    = 0u;
                s.slotUploadCopy       = 0u;
                s.pendingPresents.clear();
                s.pendingReadbacks.clear();
                if (lanes) {
                    for (auto &lane : *lanes) {
                        if (idx < lane.perSlot.size()) {
                            lane.perSlot[idx].issued    = 0u;
                            lane.perSlot[idx].sessionId = 0u;
                            lane.perSlot[idx].commands.clear();
                            if (lane.perSlot[idx].pool) {
                                lane.perSlot[idx].pool->encodedItems = 0u;
                            }
                        }
                    }
                }
                slotCursor = (idx + 1u) % static_cast<uint32_t>(slots.size());
                return BackendFrameSlot{idx, s.generation};
            }
            return FrameBusy{};
        }

        std::variant<FrameError, BackendUploadSlice>
        AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept override
        {
            if (auto err = ValidateSlot(slot)) {
                return std::move(*err);
            }
            auto &s = slots[slot.slot];
            if ((s.ticket && !s.encodeCancelled) || !s.borrower.expired()) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Cannot allocate upload while slot has active compiled/encoding work"};
            }
            if (size == 0u || !IsPowerOfTwoU64(alignment)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload allocation requires nonzero size and power-of-two alignment"};
            }

            ReclaimUploadRing();
            const uint64_t inFlight = uploadRingActiveBytes + uploadRingRetiredBytes;
            if (inFlight >= uploadRingMaxCapacity || size > uploadRingMaxCapacity - inFlight) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Upload allocation exceeds context maxUploadBytes"};
            }
            auto offset = TryPlaceUploadRing(size, alignment);
            if (!offset) {
                const uint64_t cap         = uploadRingCapacity;
                const uint64_t maxCap      = uploadRingMaxCapacity;
                const uint64_t doubled     = (cap > UINT64_MAX / 2u) ? maxCap : (cap * 2u);
                const uint64_t alignedSize = AlignUpU64(size, 4096u);
                const uint64_t minDesired  = (alignedSize <= maxCap) ? alignedSize : size;
                const uint64_t desired     = std::min<uint64_t>(std::max<uint64_t>(doubled, minDesired), maxCap);
                if (desired <= cap || desired < size) {
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Per-context persistent upload ring exhausted"};
                }
                if (!AllocateContextUploadRing(desired, /*countAsNativeCreate=*/true)) {
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to grow mock upload ring"};
                }
                ++s.slotNativeCreated;
                offset = TryPlaceUploadRing(size, alignment);
                if (!offset) {
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Upload alignment exceeds grown upload ring capacity"};
                }
            }

            uploadRingSpans.push_back(MockContextUploadSpan{*offset, *offset + size, s.timelineValue});
            uploadRingTail = *offset + size;
            uploadRingActiveBytes += size;
            const uint64_t totalInFlight = uploadRingActiveBytes + uploadRingRetiredBytes;
            if (totalInFlight > uploadRingHighWaterBytes) {
                uploadRingHighWaterBytes = totalInFlight;
            }
            if (s.timelineValue > uploadRingLastUsedValue) {
                uploadRingLastUsedValue = s.timelineValue;
            }
            s.slotUploadPayload += size;
            s.slotUploadCopy += size;
            return BackendUploadSlice{uploadRingHandle, uploadRingStorage->data() + *offset, *offset, size, uploadRingId};
        }

        FrameCompileResult Compile(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept override
        {
            if (!graph) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "FrozenFrameGraph is null"};
            }
            if (auto err = ValidateSlot(slot)) {
                return std::move(*err);
            }
            auto &s = slots[slot.slot];
            if ((s.ticket && !s.encodeCancelled) || !s.borrower.expired()) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Slot already has active compiled or encoding work"};
            }
            if (auto injected = backend.TakeInjectedCompileFailure()) {
                return std::move(*injected);
            }

            auto analyzed = AnalyzeFrameGraph(*graph);
            if (auto *err = std::get_if<FrameError>(&analyzed)) {
                return std::move(*err);
            }
            auto analysis = std::move(std::get<FrameGraphAnalysis>(analyzed));

            const auto &data = graph->GetData();
            const auto &caps = backend.GetCapabilities();

            // Validate depth/stencil MSAA resolve against BackendCapabilities.
            for (const uint32_t pIdx : analysis.livePasses) {
                if (const auto *raster = std::get_if<FrameRasterPass>(&data.passes[pIdx])) {
                    if (raster->depth && raster->depth->resolve.has_value()) {
                        if (!caps.supportsDepthStencilResolve ||
                            !IsDepthResolveModeSupported(raster->depth->resolve->mode, caps.supportedDepthResolveModeMask)) {
                            return FrameError{FrameErrorCode::UNSUPPORTED, "Depth/stencil MSAA resolve is not supported by this backend"};
                        }
                    }
                }
            }

            // Validate non-transient handles via lock-free PagedHandleTable lookups.
            for (const auto &b : data.buffers) {
                if (b.transient) {
                    continue;
                }
                const auto rec = backend.buffers.Lookup(b.buffer);
                if (!rec) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale buffer handle"};
                }
                if (b.size != rec->desc.size || (b.usage.value & ~rec->desc.usage.value) != 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph buffer size or usage does not match backend buffer"};
                }
            }
            for (const auto &img : data.images) {
                if (img.transient) {
                    continue;
                }
                if (img.surface.IsValid()) {
                    const auto surf = backend.surfaces.Lookup(img.surface);
                    if (!surf) {
                        return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale surface handle"};
                    }
                    if (auto ownerErr = backend.ClaimSurfaceOwner(*surf, timelineId)) {
                        return std::move(*ownerErr);
                    }
                    std::lock_guard slock(surf->mutex);
                    const auto      it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                        return a.acquireSerial == img.surfaceAcquireSerial && !a.submitted;
                    });
                    if (it == surf->activeAcquires.end()) {
                        return FrameError{FrameErrorCode::STALE_LEASE, "Graph references inactive surface acquire serial"};
                    }
                    if (img.image.IsValid() && img.image != it->imageHandle) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph image handle does not match surface acquire"};
                    }
                } else {
                    const auto rec = backend.images.Lookup(img.image);
                    if (!rec) {
                        return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale image handle"};
                    }
                    if (rec->surfaceOwned) {
                        const auto surf = backend.surfaces.Lookup(rec->surfaceHandle);
                        if (!surf) {
                            return FrameError{FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active"};
                        }
                        if (auto ownerErr = backend.ClaimSurfaceOwner(*surf, timelineId)) {
                            return std::move(*ownerErr);
                        }
                        std::lock_guard slock(surf->mutex);
                        if (std::none_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                                return a.acquireSerial == rec->surfaceAcquireSerial && !a.submitted;
                            })) {
                            return FrameError{FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active"};
                        }
                    }
                    if (rec->desc.format != img.descriptor.format || rec->desc.extent.width != img.descriptor.extent.width ||
                        rec->desc.extent.height != img.descriptor.extent.height || rec->desc.extent.depth != img.descriptor.extent.depth ||
                        rec->desc.mipLevels != img.descriptor.mipLevels || rec->desc.arrayLayers != img.descriptor.arrayLayers ||
                        (img.descriptor.usage.value & ~rec->desc.usage.value) != 0u) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph image descriptor does not match backend image"};
                    }
                }
            }

            uint64_t bgHits        = 0u;
            uint64_t bgMisses      = 0u;
            uint32_t nativeCreated = s.slotNativeCreated;
            uint32_t transientUsed = 0u;
            const SyncPoint useSync{timelineId, s.timelineValue};
            auto            isRetiredFn = [this](const RetireSet &rs) noexcept { return backend.IsRetired(rs); };

            auto checkShader = [&](ShaderHandle sh, uint64_t &outFingerprint) -> std::optional<FrameError> {
                const auto rec = backend.shaders.Lookup(sh);
                if (!rec) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale shader handle"};
                }
                outFingerprint = rec->fingerprint;
                return std::nullopt;
            };

            auto checkAndCacheGroups = [&](const FrameBindingGroups &groups) -> std::optional<FrameError> {
                for (const auto &use : groups) {
                    if (!use.group) {
                        continue;
                    }
                    const auto &gdata = use.group->GetData();
                    uint64_t    fp    = 0u;
                    if (auto err = checkShader(gdata.layoutOwner, fp)) {
                        return err;
                    }

                    bool                 allPersistent = true;
                    BindingGroupCacheKey bgKey{};
                    bgKey.layoutFingerprint = fp;
                    bgKey.set               = gdata.set;
                    bgKey.resources.reserve(gdata.buffers.size() + gdata.images.size());
                    bgKey.samplers.reserve(gdata.samplers.size());

                    SamplerTableCacheKey smpKey{};
                    smpKey.samplers.reserve(gdata.samplers.size());

                    for (const auto &bufBind : gdata.buffers) {
                        if (bufBind.range.buffer.index >= data.buffers.size()) {
                            allPersistent = false;
                            continue;
                        }
                        const auto &gbuf = data.buffers[bufBind.range.buffer.index];
                        if (gbuf.transient) {
                            allPersistent = false;
                            continue;
                        }
                        const auto rec = backend.buffers.Lookup(gbuf.buffer);
                        if (!rec || rec->internalUploadPage) {
                            allPersistent = false;
                            continue;
                        }
                        BindingGroupResourceEntry entry{};
                        entry.binding        = bufBind.binding;
                        entry.kind           = BindingGroupResourceKind::BUFFER;
                        entry.handleIndex    = gbuf.buffer.index;
                        entry.handleGen      = gbuf.buffer.generation;
                        entry.bindingVersion = rec->bindingVersion.load(std::memory_order_acquire);
                        entry.offset         = bufBind.range.offset;
                        entry.range          = bufBind.range.size;
                        entry.extraFlags     = (static_cast<uint32_t>(bufBind.kind) << 24u) | (static_cast<uint32_t>(bufBind.resourceAccess) << 16u) |
                                               (static_cast<uint32_t>(bufBind.bufferKind) << 8u) | (bufBind.elementStride & 0xFFu);
                        bgKey.resources.push_back(entry);
                    }
                    for (const auto &imgBind : gdata.images) {
                        if (imgBind.image.index >= data.images.size()) {
                            allPersistent = false;
                            continue;
                        }
                        const auto &gimg = data.images[imgBind.image.index];
                        if (gimg.transient || gimg.surface.IsValid()) {
                            allPersistent = false;
                            continue;
                        }
                        const auto rec = backend.images.Lookup(gimg.image);
                        if (!rec || rec->surfaceOwned) {
                            allPersistent = false;
                            continue;
                        }
                        BindingGroupResourceEntry entry{};
                        entry.binding        = imgBind.binding;
                        entry.kind           = BindingGroupResourceKind::IMAGE;
                        entry.handleIndex    = gimg.image.index;
                        entry.handleGen      = gimg.image.generation;
                        entry.bindingVersion = rec->bindingVersion.load(std::memory_order_acquire);
                        entry.imageView      = imgBind.view;
                        entry.extraFlags     = (static_cast<uint32_t>(imgBind.kind) << 8u) | (imgBind.unfilteredLoad ? 1u : 0u);
                        bgKey.resources.push_back(entry);
                    }
                    for (const auto &smp : gdata.samplers) {
                        const auto rec = backend.samplers.Lookup(smp.sampler);
                        if (!rec) {
                            return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale sampler handle"};
                        }
                        bgKey.samplers.push_back(BindingGroupSamplerEntry{smp.binding, rec->desc});
                        smpKey.samplers.push_back(rec->desc);
                    }

                    const uint32_t descCount = std::max<uint32_t>(1u, static_cast<uint32_t>(gdata.buffers.size() + gdata.images.size()));
                    if (allPersistent && !bgKey.resources.empty()) {
                        const uint32_t blockSize = PowerOfTwoBlockAllocator::RoundUpPow2(descCount);
                        bgKey.descriptorCount    = blockSize;
                        bgKey.ComputeHash();
                        auto acq = backend.bindingGroupCache.Acquire(
                            std::move(bgKey), blockSize, useSync, isRetiredFn,
                            [this, blockSize]() -> std::variant<FrameError, MockBindingGroupBlock> {
                                std::lock_guard lock(backend.region2AllocMutex);
                                uint32_t        allocatedSize = 0u;
                                const auto      off           = backend.region2BgAllocator.Allocate(blockSize, &allocatedSize);
                                if (!off) {
                                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Region 2 BindingGroupCache block allocator full"};
                                }
                                return MockBindingGroupBlock{*off, allocatedSize};
                            });
                        if (auto *res = std::get_if<BindingGroupCache<MockBindingGroupBlock>::AcquireResult>(&acq)) {
                            if (res->hit) {
                                ++bgHits;
                            } else {
                                ++bgMisses;
                                ++nativeCreated;
                            }
                        } else {
                            // Region 2 full of in-flight entries: safely fall back to Region 3 transient ring.
                            ++bgMisses;
                            transientUsed += descCount;
                        }
                    } else {
                        transientUsed += descCount;
                    }

                    if (!smpKey.samplers.empty()) {
                        const uint32_t smpBlock = PowerOfTwoBlockAllocator::RoundUpPow2(static_cast<uint32_t>(smpKey.samplers.size()));
                        smpKey.ComputeHash();
                        auto smpAcq = backend.samplerTableCache.Acquire(
                            std::move(smpKey), smpBlock, useSync, isRetiredFn,
                            [this, smpBlock]() -> std::variant<FrameError, MockBindingGroupBlock> {
                                std::lock_guard lock(backend.region2AllocMutex);
                                uint32_t        allocatedSize = 0u;
                                const auto      off           = backend.region2SamplerAllocator.Allocate(smpBlock, &allocatedSize);
                                if (!off) {
                                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Region 2 sampler table allocator full"};
                                }
                                return MockBindingGroupBlock{*off, allocatedSize};
                            });
                        (void)smpAcq;
                    }
                }
                return std::nullopt;
            };

            for (const auto &pass : data.passes) {
                uint64_t fp = 0u;
                if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                    for (const auto &draw : raster->draws) {
                        if (auto err = checkShader(draw.shader, fp)) {
                            return std::move(*err);
                        }
                        if (auto err = checkAndCacheGroups(draw.groups)) {
                            return std::move(*err);
                        }
                    }
                } else if (const auto *compute = std::get_if<FrameComputePass>(&pass)) {
                    if (auto err = checkShader(compute->shader, fp)) {
                        return std::move(*err);
                    }
                    if (auto err = checkAndCacheGroups(compute->groups)) {
                        return std::move(*err);
                    }
                }
            }

            if (analysis.livePasses.empty()) {
                return FrameNoWork{};
            }

            // Validate context-owned tracked resource boundary states.
            auto changes = std::make_shared<MockStateChanges>();
            for (const uint32_t bIdx : analysis.usedBuffers) {
                const auto &b = data.buffers[bIdx];
                if (b.transient) {
                    continue;
                }
                const auto it = trackedBuffers.find(b.buffer);
                if (it == trackedBuffers.end()) {
                    continue;
                }
                if (it->second.snapshot.accepted != b.initial) {
                    return FrameError{FrameErrorCode::INVALID_STATE, "Buffer initial state differs from tracked accepted state"};
                }
                changes->buffers.push_back({b.buffer, b.final});
            }
            for (const uint32_t iIdx : analysis.usedImages) {
                const auto &img = data.images[iIdx];
                if (img.transient) {
                    continue;
                }
                const auto it = trackedImages.find(img.image);
                if (it == trackedImages.end()) {
                    continue;
                }
                if (it->second.snapshot.acceptedContents) {
                    const auto requested = ResolveInitializedImageContents(img);
                    if (const auto *err = std::get_if<FrameError>(&requested)) {
                        return *err;
                    }
                    const auto &accepted = *it->second.snapshot.acceptedContents;
                    for (const auto range : std::get<ResolvedImageContents>(requested).ranges) {
                        const auto containing = std::lower_bound(accepted.begin(), accepted.end(), range.begin,
                                                                 [](const auto span, uint64_t start) { return span.end <= start; });
                        if (containing == accepted.end() || containing->begin > range.begin || containing->end < range.end) {
                            return FrameError{FrameErrorCode::INVALID_STATE, "Image contents exceed accepted queue contents"};
                        }
                    }
                }
                if (it->second.snapshot.accepted != img.initial) {
                    return FrameError{FrameErrorCode::INVALID_STATE, "Image initial state differs from tracked accepted state"};
                }
                changes->images.push_back({img.image, img.final, analysis.finalImageContents[iIdx]});
            }

            auto compiled                = std::make_unique<MockCompiledFrame>();
            compiled->identity           = {slot, graph->GetId(), ++recordingId};
            compiled->graph              = std::move(graph);
            compiled->analysis           = std::move(analysis);
            compiled->borrower           = std::make_shared<const uint8_t>(0);
            compiled->stateChanges       = std::move(changes);
            compiled->bindingGroupHits   = bgHits;
            compiled->bindingGroupMisses = bgMisses;
            compiled->nativeCreated      = nativeCreated;
            compiled->transientDescsUsed = transientUsed;
            compiled->SetOwnerToken(this);

            if (s.ticket && s.encodeCancelled) {
                s.ticket.reset();
                s.parallelBatch.reset();
                s.encoded         = FramePending{};
                s.encodeCancelled = false;
            }
            s.borrower        = compiled->borrower;
            s.issuedPlan      = compiled.get();
            s.issuedIdentity  = compiled->identity;
            s.issuedRecording = nullptr;
            return std::unique_ptr<BackendCompiledFrame>(std::move(compiled));
        }

        FrameDispatchResult Dispatch(std::unique_ptr<BackendCompiledFrame> &compiled, const RenderWorkerPool *workerPool) noexcept override
        {
            if (!compiled) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compiled frame is null"};
            }
            if (compiled->GetOwnerToken() != this) {
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "Compiled frame belongs to a different IFrameContext"};
            }
            const auto id = compiled->GetIdentity();
            if (auto err = ValidateSlot(id.slot)) {
                return std::move(*err);
            }
            auto &s = slots[id.slot.slot];
            if (compiled.get() != s.issuedPlan || id != s.issuedIdentity || s.ticket) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Compiled frame does not match active slot"};
            }

            std::unique_ptr<MockCompiledFrame> plan(static_cast<MockCompiledFrame *>(compiled.release()));
            s.issuedPlan     = nullptr;
            s.issuedIdentity = {};
            const EncodingTicket ticket{id, ++sessionId};
            s.ticket          = ticket;
            s.encodeCancelled = false;

            const auto injectedEncodeErr = backend.TakeInjectedEncodeFailure();

            if (workerPool && workerPool->GetWorkerCount() > 0u) {
                if (workerPool->GetGeneration() != lastPoolGeneration || workerPool->GetWorkerCount() != lastWorkerCount) {
                    RebuildLanes(workerPool->GetWorkerCount(), workerPool->GetGeneration());
                }

                auto batch                 = std::make_shared<ParallelEncodeBatch>();
                batch->ticket              = ticket;
                batch->parallelPassIndices = plan->analysis.livePasses;
                batch->plan                = std::shared_ptr<MockCompiledFrame>(std::move(plan));
                batch->slotIndex           = id.slot.slot;
                batch->aliasing            = backend.GetTransientAliasingMode();
                batch->lanesPin            = lanes;
                batch->injectedError       = injectedEncodeErr;

                if (batch->parallelPassIndices.empty()) {
                    auto rec = BuildRecordedFromBatch(*batch, 1u, s);
                    if (auto *err = std::get_if<FrameError>(&rec)) {
                        s.encoded = EncodingFailed{std::move(*err)};
                    } else {
                        auto r            = std::move(std::get<std::unique_ptr<MockRecordedFrame>>(rec));
                        s.issuedRecording = r.get();
                        s.encoded         = std::unique_ptr<RecordedFrame>(std::move(r));
                    }
                    return ticket;
                }

                auto sharedNotify = shared;
                auto dispatchErr  = DispatchParallelBatch(
                    *workerPool, initInfo.maxRecordingsPerSlot, batch, batch->parallelPassIndices.size(),
                    [sharedNotify]() { sharedNotify->InvokeNotify(); },
                    "Mock encode task budget exceeded", "Mock dispatcher rejected parallel batch",
                    [](ParallelEncodeBatch &b, uint32_t itemIdx, const RenderWorkerContext &workerCtx) -> bool {
                        if (b.injectedError) {
                            b.errors[itemIdx] = *b.injectedError;
                            return false;
                        }
                        if (workerCtx.poolGeneration != b.poolGeneration || workerCtx.workerIndex >= b.workerCount) {
                            b.errors[itemIdx] = FrameError{FrameErrorCode::INVALID_STATE, "Worker context generation or index mismatch"};
                            return false;
                        }
                        if (b.lanesPin && workerCtx.workerIndex < b.lanesPin->size()) {
                            auto &laneSlot = (*b.lanesPin)[workerCtx.workerIndex].perSlot[b.slotIndex];
                            laneSlot.sessionId = b.ticket.sessionId;
                            ++laneSlot.issued;
                            laneSlot.commands.push_back(b.parallelPassIndices[itemIdx]);
                            if (laneSlot.pool) {
                                ++laneSlot.pool->encodedItems;
                            }
                        }
                        b.fragments[itemIdx] = workerCtx.workerIndex;
                        return true;
                    });
                if (dispatchErr) {
                    s.encoded = EncodingFailed{std::move(*dispatchErr)};
                    return ticket;
                }
                s.parallelBatch = std::move(batch);
                s.encoded       = FramePending{};
                return ticket;
            }

            if (injectedEncodeErr) {
                s.encoded = EncodingFailed{*injectedEncodeErr};
                return ticket;
            }
            auto rec                          = std::make_unique<MockRecordedFrame>();
            rec->identity                     = plan->identity;
            rec->SetOwnerToken(this);
            rec->hasReceipt                   = true;
            rec->receipt                      = {plan->graph, plan->analysis.livePasses};
            rec->borrower                     = plan->borrower;
            rec->stateChanges                 = plan->stateChanges;
            rec->telemetry                    = BuildMockTelemetry(*plan->graph, plan->analysis, backend.GetTransientAliasingMode(), 1u);
            rec->telemetry.encodeTasks        = static_cast<uint32_t>(plan->analysis.livePasses.size());
            rec->telemetry.encodeBatches      = 1u;
            rec->telemetry.nativeObjectsCreated    = plan->nativeCreated;
            rec->telemetry.bindingGroupCacheHits   = plan->bindingGroupHits;
            rec->telemetry.bindingGroupCacheMisses = plan->bindingGroupMisses;
            rec->telemetry.ringHighWaterBytes      = uploadRingHighWaterBytes;
            rec->telemetry.uploadPayloadBytes      = s.slotUploadPayload;
            rec->telemetry.uploadCopyBytes         = s.slotUploadCopy;
            rec->telemetry.resourceDescriptorsUsed = plan->transientDescsUsed;
            s.issuedRecording                      = rec.get();
            s.encoded                              = std::unique_ptr<RecordedFrame>(std::move(rec));
            return ticket;
        }

        FrameCollectResult TryCollect(const EncodingTicket &ticket) noexcept override
        {
            if (auto err = ValidateSlot(ticket.frame.slot)) {
                return std::move(*err);
            }
            auto &s = slots[ticket.frame.slot.slot];
            if (!s.ticket || *s.ticket != ticket) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch"};
            }
            if (s.parallelBatch) {
                if (!s.parallelBatch->done.load(std::memory_order_acquire)) {
                    return FramePending{};
                }
                auto finished     = std::move(s.parallelBatch);
                s.encodeCancelled = false;
                s.ticket.reset();
                if (auto *err = FindEncodingFailure(finished->errors)) {
                    auto failedError = std::move(*err);
                    finished->plan.reset();
                    finished->profile.reset();
                    finished->lanesPin.reset();
                    return EncodingFailed{std::move(failedError)};
                }
                if (finished->cancelled.load(std::memory_order_acquire)) {
                    finished->plan.reset();
                    finished->profile.reset();
                    finished->lanesPin.reset();
                    return EncodingCancelled{};
                }
                const uint32_t workers = std::min<uint32_t>(finished->workerCount, std::max<uint32_t>(1u, finished->itemCount));
                auto           built   = BuildRecordedFromBatch(*finished, workers, s);
                finished->plan.reset();
                finished->profile.reset();
                finished->lanesPin.reset();
                if (auto *err = std::get_if<FrameError>(&built)) {
                    return EncodingFailed{std::move(*err)};
                }
                auto rec          = std::move(std::get<std::unique_ptr<MockRecordedFrame>>(built));
                s.issuedRecording = rec.get();
                return std::unique_ptr<RecordedFrame>(std::move(rec));
            }
            if (std::holds_alternative<FramePending>(s.encoded)) {
                return FramePending{};
            }
            auto result       = std::move(s.encoded);
            s.encoded         = FramePending{};
            s.encodeCancelled = false;
            s.ticket.reset();
            return result;
        }

        FrameOperationResult Cancel(const EncodingTicket &ticket) noexcept override
        {
            if (auto err = ValidateSlot(ticket.frame.slot, /*allowTerminal=*/true)) {
                return std::move(*err);
            }
            auto &s = slots[ticket.frame.slot.slot];
            if (!s.ticket || *s.ticket != ticket) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch"};
            }
            if (s.parallelBatch) {
                s.parallelBatch->cancelled.store(true, std::memory_order_release);
                // Drain every worker before returning so slot and lane memory are safe to reuse.
                DrainParallelBatch(s.parallelBatch);
                s.parallelBatch->plan.reset();
                s.parallelBatch->profile.reset();
                s.parallelBatch->lanesPin.reset();
                s.parallelBatch.reset();
                s.issuedRecording = nullptr;
                s.encoded         = EncodingCancelled{};
            } else if (!std::holds_alternative<EncodingFailed>(s.encoded)) {
                s.issuedRecording = nullptr;
                s.encoded         = EncodingCancelled{};
            }
            s.encodeCancelled = true;
            return FrameOperationComplete{};
        }

        FrameOperationResult Discard(BackendFrameSlot slot) noexcept override
        {
            if (auto err = ValidateSlot(slot, /*allowTerminal=*/true)) {
                return std::move(*err);
            }
            auto &s = slots[slot.slot];
            if ((s.ticket && !s.encodeCancelled) || !s.borrower.expired()) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Cannot discard slot while plan or encoding is active"};
            }
            if (s.ticket && s.encodeCancelled) {
                s.ticket.reset();
                s.parallelBatch.reset();
                s.encoded         = FramePending{};
                s.encodeCancelled = false;
            }
            const bool advanced = shared->MarkTicketState(s.timelineValue, MockTicketState::DISCARDED);
            s.issuedPlan        = nullptr;
            s.issuedIdentity    = {};
            s.issuedRecording   = nullptr;
            s.phase             = SlotPhase::IDLE;
            if (advanced) {
                shared->InvokeNotify();
            }
            return FrameOperationComplete{};
        }

        FrameSubmitResult Submit(std::unique_ptr<RecordedFrame>     &recorded,
                                 std::span<const SurfacePresentItem> presents,
                                 std::span<const ReadbackRequest>    readbacks) noexcept override
        {
            if (!recorded) {
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "RecordedFrame is null"}};
            }
            if (recorded->GetOwnerToken() != this) {
                return SubmissionRejected{FrameError{FrameErrorCode::WRONG_CONTEXT, "RecordedFrame belongs to a different IFrameContext"}};
            }
            if (IsLost()) {
                return SubmissionRejected{backend.MakeDeviceLostError()};
            }
            const auto id = recorded->GetIdentity();
            if (auto err = ValidateSlot(id.slot)) {
                return SubmissionRejected{std::move(*err)};
            }
            auto &s = slots[id.slot.slot];
            if (recorded.get() != s.issuedRecording || s.borrower.expired()) {
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "RecordedFrame does not match active slot"}};
            }
            auto *frame = static_cast<MockRecordedFrame *>(recorded.get());
            if (s.borrower.lock() != frame->borrower) {
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "RecordedFrame borrower mismatch"}};
            }
            if (!shared->CanSubmitInOrder(s.timelineValue)) {
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "Frames must be submitted in ascending BeginSlot order"}};
            }

            if (auto injectedRej = backend.TakeInjectedSubmitRejected()) {
                if (IsDeviceLostError(*injectedRej)) {
                    backend.InjectDeviceLost(injectedRej->message);
                }
                return SubmissionRejected{std::move(*injectedRej)};
            }

            // 1. Validate surface presents and enforce single-context surface ownership.
            std::vector<std::pair<SurfaceHandle, uint64_t>> seenPresents;
            for (const auto &item : presents) {
                if (std::any_of(seenPresents.begin(), seenPresents.end(),
                                [&](const auto &p) { return p.first == item.surface && p.second == item.acquireSerial; })) {
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate surface present item"}};
                }
                seenPresents.emplace_back(item.surface, item.acquireSerial);
                const auto surf = backend.surfaces.Lookup(item.surface);
                if (!surf) {
                    return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle in presents"}};
                }
                if (auto ownerErr = backend.ClaimSurfaceOwner(*surf, timelineId)) {
                    return SubmissionRejected{std::move(*ownerErr)};
                }
                std::lock_guard slock(surf->mutex);
                const bool      active = std::any_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                    return a.acquireSerial == item.acquireSerial && !a.submitted;
                });
                if (!active) {
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "Surface acquire serial is inactive or already submitted"}};
                }
            }

            // 2. Validate readbacks before mutating mock state.
            std::vector<CompletedReadback> stagedReadbacks;
            stagedReadbacks.reserve(readbacks.size());
            for (const auto &req : readbacks) {
                if (req.kind >= ReadbackKind::END) {
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid readback kind"}};
                }
                if (req.kind == ReadbackKind::BUFFER) {
                    const auto buf = backend.buffers.Lookup(req.buffer);
                    if (!buf) {
                        return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle"}};
                    }
                    if (!req.size || req.offset > buf->desc.size || req.size > buf->desc.size - req.offset) {
                        return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds"}};
                    }
                    if (buf->desc.memory != MemoryType::GPU_TO_CPU && buf->desc.memory != MemoryType::CPU_ONLY &&
                        !buf->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_SRC)) {
                        return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "GPU buffer readback requires TRANSFER_SRC usage"}};
                    }
                } else {
                    const auto img = backend.images.Lookup(req.image);
                    if (!img) {
                        return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle"}};
                    }
                    std::vector<uint8_t> probe;
                    if (auto err = ExtractImageReadbackSlice(img->desc, img->storage, req, /*requireTransferSrc=*/true, 0u, probe)) {
                        return SubmissionRejected{std::move(*err)};
                    }
                }
            }

            // 3. Execute mock copy/clear passes so readbacks reflect written bytes.
            if (frame->hasReceipt && frame->receipt.graph) {
                const auto &gdata = frame->receipt.graph->GetData();
                for (const uint32_t pIdx : frame->receipt.passes) {
                    if (const auto *copy = std::get_if<BufferCopyPass>(&gdata.passes[pIdx])) {
                        const auto &srcB = gdata.buffers[copy->source.index];
                        const auto &dstB = gdata.buffers[copy->destination.index];
                        if (!srcB.transient && !dstB.transient) {
                            const auto sBuf = backend.buffers.Lookup(srcB.buffer);
                            const auto dBuf = backend.buffers.Lookup(dstB.buffer);
                            if (sBuf && dBuf && sBuf->storage && dBuf->storage && copy->sourceOffset + copy->size <= sBuf->storage->size() &&
                                copy->destinationOffset + copy->size <= dBuf->storage->size()) {
                                std::lock_guard wlock(dBuf->writeMutex);
                                std::memcpy(dBuf->storage->data() + copy->destinationOffset, sBuf->storage->data() + copy->sourceOffset,
                                            static_cast<size_t>(copy->size));
                            }
                        }
                    } else if (const auto *imgCopy = std::get_if<BufferImageCopyPass>(&gdata.passes[pIdx])) {
                        const auto &gbuf = gdata.buffers[imgCopy->buffer.index];
                        const auto &gimg = gdata.images[imgCopy->image.index];
                        if (!gbuf.transient && !gimg.transient) {
                            const auto bufRec = backend.buffers.Lookup(gbuf.buffer);
                            const auto imgRec = backend.images.Lookup(gimg.image);
                            if (bufRec && imgRec && bufRec->storage) {
                                MockImageSubresourceLayout sub{};
                                if (ComputeImageSubresourceLayout(imgRec->desc, imgCopy->region.subRange.level,
                                                                  imgCopy->region.subRange.baseLayer, sub)) {
                                    const uint64_t bx       = (static_cast<uint64_t>(imgCopy->region.imageExtent.width) + sub.blockWidth - 1u) / sub.blockWidth;
                                    const uint64_t by       = (static_cast<uint64_t>(imgCopy->region.imageExtent.height) + sub.blockHeight - 1u) / sub.blockHeight;
                                    const uint64_t copyRow  = bx * sub.blockSize;
                                    const uint64_t bufPitch = imgCopy->region.bufferRowLength
                                                                  ? ((static_cast<uint64_t>(imgCopy->region.bufferRowLength) / sub.blockWidth) * sub.blockSize)
                                                                  : copyRow;
                                    if (imgCopy->direction == ImageCopyDirection::BUFFER_TO_IMAGE) {
                                        std::lock_guard wlock(imgRec->writeMutex);
                                        for (uint32_t z = 0; z < imgCopy->region.imageExtent.depth; ++z) {
                                            for (uint64_t row = 0; row < by; ++row) {
                                                const uint64_t srcOff = imgCopy->region.bufferOffset + (static_cast<uint64_t>(z) * by + row) * bufPitch;
                                                const uint64_t dstOff = sub.offset + (static_cast<uint64_t>(z) * sub.rowCount + row) * sub.rowBytes;
                                                if (srcOff + copyRow <= bufRec->storage->size() && dstOff + copyRow <= imgRec->storage.size()) {
                                                    std::memcpy(imgRec->storage.data() + dstOff, bufRec->storage->data() + srcOff,
                                                                static_cast<size_t>(copyRow));
                                                }
                                            }
                                        }
                                    } else {
                                        std::lock_guard wlock(bufRec->writeMutex);
                                        for (uint32_t z = 0; z < imgCopy->region.imageExtent.depth; ++z) {
                                            for (uint64_t row = 0; row < by; ++row) {
                                                const uint64_t srcOff = sub.offset + (static_cast<uint64_t>(z) * sub.rowCount + row) * sub.rowBytes;
                                                const uint64_t dstOff = imgCopy->region.bufferOffset + (static_cast<uint64_t>(z) * by + row) * bufPitch;
                                                if (srcOff + copyRow <= imgRec->storage.size() && dstOff + copyRow <= bufRec->storage->size()) {
                                                    std::memcpy(bufRec->storage->data() + dstOff, imgRec->storage.data() + srcOff,
                                                                static_cast<size_t>(copyRow));
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 4. Snapshot readback payloads.
            for (const auto &req : readbacks) {
                CompletedReadback done{};
                done.requestId       = req.requestId;
                done.completedSerial = s.timelineValue;
                done.succeeded       = true;
                if (req.kind == ReadbackKind::BUFFER) {
                    const auto   buf         = backend.buffers.Lookup(req.buffer);
                    const size_t resultBytes = static_cast<size_t>(std::min<uint64_t>(req.size, backend.GetMockStorageCapBytes()));
                    done.payload.assign(resultBytes, 0u);
                    if (buf && buf->storage && req.offset < buf->storage->size()) {
                        std::lock_guard wlock(buf->writeMutex);
                        const size_t    copySize = static_cast<size_t>(std::min<uint64_t>(resultBytes, buf->storage->size() - req.offset));
                        std::memcpy(done.payload.data(), buf->storage->data() + req.offset, copySize);
                    }
                } else {
                    const auto img = backend.images.Lookup(req.image);
                    if (img) {
                        std::lock_guard wlock(img->writeMutex);
                        (void)ExtractImageReadbackSlice(img->desc, img->storage, req, /*requireTransferSrc=*/true,
                                                        backend.GetMockStorageCapBytes(), done.payload);
                    }
                }
                stagedReadbacks.push_back(std::move(done));
            }

            // 5. Commit submission.
            const SubmissionToken token{id.slot, s.timelineValue};
            s.token = token;
            s.pendingPresents.assign(presents.begin(), presents.end());
            for (const auto &item : presents) {
                if (const auto surf = backend.surfaces.Lookup(item.surface)) {
                    std::lock_guard slock(surf->mutex);
                    for (auto &a : surf->activeAcquires) {
                        if (a.acquireSerial == item.acquireSerial) {
                            a.submitted = true;
                            break;
                        }
                    }
                }
            }
            if (frame->stateChanges) {
                const auto &sc = *static_cast<const MockStateChanges *>(frame->stateChanges.get());
                for (const auto &bc : sc.buffers) {
                    if (const auto it = trackedBuffers.find(bc.handle); it != trackedBuffers.end()) {
                        it->second.snapshot.accepted       = bc.final;
                        it->second.snapshot.acceptedSerial = s.timelineValue;
                        ++it->second.pending;
                    }
                }
                for (const auto &ic : sc.images) {
                    if (const auto it = trackedImages.find(ic.handle); it != trackedImages.end()) {
                        it->second.snapshot.accepted         = ic.final;
                        it->second.snapshot.acceptedContents = ic.contents;
                        it->second.snapshot.acceptedSerial   = s.timelineValue;
                        ++it->second.pending;
                    }
                }
            }

            backend.RecordSubmittedFrame(
                MockSubmittedFrame{s.timelineValue, id.graphId, frame->telemetry.livePasses, static_cast<uint32_t>(readbacks.size()), timelineId});
            s.pendingReadbacks = std::move(stagedReadbacks);
            s.retained         = std::move(recorded);
            s.phase            = SlotPhase::SUBMITTED;
            shared->lastSubmittedValue.store(s.timelineValue, std::memory_order_release);
            (void)shared->MarkTicketState(s.timelineValue, MockTicketState::SUBMITTED);

            if (backend.ShouldAutoCompleteFrames()) {
                shared->CompleteGpuUpTo(s.timelineValue);
            }
            return SubmissionAccepted{token};
        }

        size_t PollCompleted(std::span<FrameCompletion> destination) noexcept override
        {
            const uint64_t completedVal = CompletedValue();
            const bool     lost         = IsLost();
            size_t         written      = 0u;

            for (auto &s : slots) {
                if (written == destination.size()) {
                    break;
                }
                if (s.phase != SlotPhase::SUBMITTED || !s.retained || s.reported) {
                    continue;
                }
                const bool ready = lost || s.timelineValue <= completedVal;
                if (!ready) {
                    continue;
                }

                auto &out      = destination[written++];
                out.token      = s.token;
                out.error      = {};
                out.gpuProfile = {};
                out.telemetry  = {};
                s.reported     = true;

                if (lost) {
                    out.status = FrameCompletionStatus::DEVICE_LOST;
                    out.error  = backend.MakeDeviceLostError();
                    for (auto &rb : s.pendingReadbacks) {
                        rb.succeeded = false;
                        rb.error     = out.error;
                        rb.payload.clear();
                        readyReadbacks.push_back(std::move(rb));
                    }
                    s.pendingReadbacks.clear();
                    continue;
                }

                out.status                       = FrameCompletionStatus::COMPLETE;
                const auto &rec                  = static_cast<const MockRecordedFrame &>(*s.retained);
                out.telemetry                    = rec.telemetry;
                out.telemetry.ringHighWaterBytes = std::max(out.telemetry.ringHighWaterBytes, uploadRingHighWaterBytes);
                if (gpuProfiling) {
                    FrameGpuProfile prof{};
                    prof.totalMilliseconds = 0.25;
                    out.gpuProfile         = std::move(prof);
                }
                ApplyTrackedCompletions(rec, s.timelineValue);
                for (auto &rb : s.pendingReadbacks) {
                    readyReadbacks.push_back(std::move(rb));
                }
                s.pendingReadbacks.clear();
                RetireSlotPresents(s);
                s.retained.reset();
                s.phase = SlotPhase::IDLE;
            }
            if (written > 0u) {
                PruneDestroyedTracked();
            }
            return written;
        }

        std::vector<CompletedReadback> ConsumeReadbacks() noexcept override
        {
            const uint64_t completedVal = CompletedValue();
            if (IsLost()) {
                const auto lostErr = backend.MakeDeviceLostError();
                for (auto &s : slots) {
                    if (s.phase == SlotPhase::SUBMITTED && !s.pendingReadbacks.empty()) {
                        for (auto &rb : s.pendingReadbacks) {
                            rb.succeeded = false;
                            rb.error     = lostErr;
                            rb.payload.clear();
                            readyReadbacks.push_back(std::move(rb));
                        }
                        s.pendingReadbacks.clear();
                    }
                }
            } else {
                for (auto &s : slots) {
                    if (s.phase == SlotPhase::SUBMITTED && !s.reported && s.timelineValue <= completedVal && !s.pendingReadbacks.empty()) {
                        for (auto &rb : s.pendingReadbacks) {
                            readyReadbacks.push_back(std::move(rb));
                        }
                        s.pendingReadbacks.clear();
                    }
                }
            }
            std::vector<CompletedReadback> out;
            out.swap(readyReadbacks);
            return out;
        }

        TimelineId GetTimelineId() const noexcept override
        {
            return timelineId;
        }

        uint64_t ExpectedValue(BackendFrameSlot slot) const noexcept override
        {
            if (!slot.IsValid() || UnpackSlotContextTag(slot.generation) != contextTag || slot.slot >= slots.size()) {
                return 0u;
            }
            const auto &s = slots[slot.slot];
            if (s.generation != slot.generation || s.phase == SlotPhase::IDLE) {
                return 0u;
            }
            return s.timelineValue;
        }

        uint64_t CompletedValue() const noexcept override
        {
            return backend.timelines.GetCompleted(timelineId);
        }

        FrameOperationResult TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            if (!IsValidFrameBufferState(initial)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid initial buffer state"};
            }
            if (!backend.buffers.Lookup(handle)) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle"};
            }
            PruneDestroyedTracked();
            if (trackedBuffers.contains(handle)) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Buffer handle is already tracked"};
            }
            if (trackedBuffers.size() + trackedImages.size() >= initInfo.trackedResources) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Tracked resource limit reached"};
            }
            TrackedBufferEntry entry{};
            entry.snapshot.accepted  = initial;
            entry.snapshot.completed = initial;
            trackedBuffers.emplace(handle, entry);
            return FrameOperationComplete{};
        }

        FrameOperationResult TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            const auto rec = backend.images.Lookup(handle);
            if (!rec) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale image handle"};
            }
            const uint64_t subresources = static_cast<uint64_t>(rec->desc.mipLevels) * rec->desc.arrayLayers;
            if (auto err = ValidateImageBoundaryState(initial, subresources)) {
                return *err;
            }
            PruneDestroyedTracked();
            if (trackedImages.contains(handle)) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Image handle is already tracked"};
            }
            if (trackedBuffers.size() + trackedImages.size() >= initInfo.trackedResources ||
                subresources > initInfo.trackedImageSubresources - trackedImageSubresources) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Tracked image budget exceeded"};
            }
            ImageContentSnapshot contents;
            if (initial == ImageLayout::UNDEFINED) {
                contents = std::make_shared<const std::vector<ImageContentSpan>>();
            }
            TrackedImageEntry entry{};
            entry.snapshot.accepted          = initial;
            entry.snapshot.completed         = initial;
            entry.snapshot.acceptedContents  = contents;
            entry.snapshot.completedContents = contents;
            entry.subresourceCount           = static_cast<uint32_t>(subresources);
            trackedImages.emplace(handle, std::move(entry));
            trackedImageSubresources += static_cast<uint32_t>(subresources);
            return FrameOperationComplete{};
        }

        std::variant<FrameError, TrackedBufferStateSnapshot> GetBufferState(BufferHandle handle) const noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            const auto it = trackedBuffers.find(handle);
            if (it == trackedBuffers.end()) {
                if (handle.IsValid() && !backend.buffers.Lookup(handle)) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Tracked buffer has been destroyed"};
                }
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked"};
            }
            if (it->second.destroyed || !backend.buffers.Lookup(handle)) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Tracked buffer has been destroyed"};
            }
            return it->second.snapshot;
        }

        std::variant<FrameError, TrackedImageStateSnapshot> GetImageState(ImageHandle handle) const noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            const auto it = trackedImages.find(handle);
            if (it == trackedImages.end()) {
                if (handle.IsValid() && !backend.images.Lookup(handle)) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Tracked image has been destroyed"};
                }
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked"};
            }
            if (it->second.destroyed || !backend.images.Lookup(handle)) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Tracked image has been destroyed"};
            }
            return it->second.snapshot;
        }

        FrameOperationResult UntrackBuffer(BufferHandle handle) noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            const auto it = trackedBuffers.find(handle);
            if (it == trackedBuffers.end() || it->second.destroyed) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked"};
            }
            if (it->second.pending > 0u || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Cannot untrack buffer with in-flight work"};
            }
            trackedBuffers.erase(it);
            return FrameOperationComplete{};
        }

        FrameOperationResult UntrackImage(ImageHandle handle) noexcept override
        {
            if (IsLost()) {
                return backend.MakeDeviceLostError();
            }
            const auto it = trackedImages.find(handle);
            if (it == trackedImages.end() || it->second.destroyed) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked"};
            }
            if (it->second.pending > 0u || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Cannot untrack image with in-flight work"};
            }
            trackedImageSubresources -= it->second.subresourceCount;
            trackedImages.erase(it);
            return FrameOperationComplete{};
        }

        void SetCompletionNotify(std::function<void()> callback) override
        {
            std::function<void()> prev;
            {
                std::lock_guard lock(shared->notifyMutex);
                prev                     = std::move(shared->completionNotify);
                shared->completionNotify = std::move(callback);
            }
        }

        bool SetGpuProfilingEnabled(bool enabled) noexcept override
        {
            gpuProfiling = enabled;
            return true;
        }

        bool IsGpuProfilingEnabled() const noexcept override
        {
            return gpuProfiling;
        }

        void WaitIdle() noexcept override
        {
            DrainAllContextJobs();
            const uint64_t lastSub = shared->lastSubmittedValue.load(std::memory_order_acquire);
            if (!IsLost() && lastSub > 0u) {
                shared->CompleteGpuUpTo(lastSub);
            }
            const bool lost = IsLost();
            for (auto &s : slots) {
                if (s.phase != SlotPhase::SUBMITTED) {
                    continue;
                }
                if (!lost && !s.reported) {
                    for (auto &rb : s.pendingReadbacks) {
                        readyReadbacks.push_back(std::move(rb));
                    }
                    s.pendingReadbacks.clear();
                } else {
                    if (lost && !s.pendingReadbacks.empty()) {
                        const auto lostErr = backend.MakeDeviceLostError();
                        for (auto &rb : s.pendingReadbacks) {
                            rb.succeeded = false;
                            rb.error     = lostErr;
                            rb.payload.clear();
                            readyReadbacks.push_back(std::move(rb));
                        }
                        s.pendingReadbacks.clear();
                    } else {
                        s.pendingReadbacks.clear();
                    }
                    s.reported = true;
                    RetireSlotPresents(s);
                    s.retained.reset();
                    s.phase = SlotPhase::IDLE;
                }
            }
        }

    private:
        // Shared completion state accessed safely by backend completion control and worker notifications.
        struct SharedSyncState {
            SharedSyncState(TimelineRegistry &reg, TimelineId id) noexcept : timelines(reg), timelineId(id)
            {
            }

            void RecordBegun(uint64_t val)
            {
                std::lock_guard lock(ticketMutex);
                tickets.push_back(MockTimelineTicket{val, MockTicketState::BEGUN});
            }

            bool CanSubmitInOrder(uint64_t val) const noexcept
            {
                std::lock_guard lock(ticketMutex);
                for (const auto &t : tickets) {
                    if (t.value >= val) {
                        break;
                    }
                    if (t.state == MockTicketState::BEGUN) {
                        return false;
                    }
                }
                return true;
            }

            bool AdvanceLocked() noexcept
            {
                uint64_t highest = 0u;
                while (!tickets.empty()) {
                    const auto st = tickets.front().state;
                    if (st == MockTicketState::GPU_COMPLETE || st == MockTicketState::DISCARDED) {
                        highest = std::max(highest, tickets.front().value);
                        tickets.pop_front();
                    } else {
                        break;
                    }
                }
                if (highest > 0u) {
                    return timelines.AdvanceCompleted(timelineId, highest);
                }
                return false;
            }

            bool MarkTicketState(uint64_t val, MockTicketState st) noexcept
            {
                std::lock_guard lock(ticketMutex);
                for (auto &t : tickets) {
                    if (t.value == val) {
                        t.state = st;
                        break;
                    }
                }
                return AdvanceLocked();
            }

            void CompleteGpuUpTo(uint64_t targetVal) noexcept
            {
                bool advanced = false;
                {
                    std::lock_guard lock(ticketMutex);
                    for (auto &t : tickets) {
                        if (t.value <= targetVal && t.state == MockTicketState::SUBMITTED) {
                            t.state = MockTicketState::GPU_COMPLETE;
                        }
                    }
                    advanced = AdvanceLocked();
                }
                if (advanced) {
                    InvokeNotify();
                }
            }

            void OnDeviceLost() noexcept
            {
                deviceLost.store(true, std::memory_order_release);
                InvokeNotify();
            }

            void InvokeNotify() noexcept
            {
                std::function<void()> cb;
                {
                    std::lock_guard lock(notifyMutex);
                    cb = completionNotify;
                }
                if (cb) {
                    cb();
                }
            }

            TimelineRegistry              &timelines;
            TimelineId                     timelineId = INVALID_TIMELINE_ID;
            std::atomic_uint64_t           lastSubmittedValue{0u};
            std::atomic_bool               deviceLost{false};
            mutable std::mutex             ticketMutex;
            std::deque<MockTimelineTicket> tickets;
            mutable std::mutex             notifyMutex;
            std::function<void()>          completionNotify;
        };

        struct ContextSlot {
            uint64_t                             localGeneration   = 0;
            uint64_t                             generation        = 0;
            uint64_t                             timelineValue     = 0;
            SlotPhase                            phase             = SlotPhase::IDLE;
            SubmissionToken                      token;
            std::weak_ptr<const uint8_t>         borrower;
            const BackendCompiledFrame          *issuedPlan        = nullptr;
            CompiledFrameIdentity                issuedIdentity;
            const RecordedFrame                 *issuedRecording   = nullptr;
            std::unique_ptr<RecordedFrame>       retained;
            std::optional<EncodingTicket>        ticket;
            std::shared_ptr<ParallelEncodeBatch> parallelBatch;
            FrameCollectResult                   encoded           = FramePending{};
            bool                                 encodeCancelled   = false;
            bool                                 reported          = false;
            uint32_t                             slotNativeCreated = 0;
            uint64_t                             slotUploadPayload = 0;
            uint64_t                             slotUploadCopy    = 0;
            std::vector<SurfacePresentItem>      pendingPresents;
            std::vector<CompletedReadback>       pendingReadbacks;
        };

        bool IsLost() const noexcept
        {
            return shared->deviceLost.load(std::memory_order_acquire) || backend.IsDeviceLost();
        }

        std::optional<FrameError> ValidateSlot(BackendFrameSlot slot, bool allowTerminal = false) const noexcept
        {
            if (!allowTerminal && IsLost()) {
                return backend.MakeDeviceLostError();
            }
            if (!slot.IsValid()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Frame slot is invalid"};
            }
            if (UnpackSlotContextTag(slot.generation) != contextTag) {
                return FrameError{FrameErrorCode::WRONG_CONTEXT, "Frame slot belongs to a different IFrameContext"};
            }
            if (slot.slot >= slots.size() || slots[slot.slot].generation != slot.generation) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Frame slot generation is stale"};
            }
            if (slots[slot.slot].phase != SlotPhase::RECORDING) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Frame slot is not in recording state"};
            }
            return std::nullopt;
        }

        void RebuildLanes(uint32_t workerCount, uint64_t poolGen)
        {
            if (lanes) {
                auto      oldLanes = std::move(lanes);
                RetireSet retire;
                const uint64_t allocVal = backend.timelines.GetAllocated(timelineId);
                if (allocVal > 0u) {
                    retire.points.push_back(SyncPoint{timelineId, allocVal});
                }
                backend.EnqueueRetire(std::move(retire), [oldLanes = std::move(oldLanes)]() mutable { oldLanes.reset(); });
                ++laneRebuildCount;
            }
            auto nextLanes = std::make_shared<std::vector<ParallelLane<MockLanePool, uint32_t>>>(workerCount + 1u);
            for (uint32_t w = 0; w <= workerCount; ++w) {
                (*nextLanes)[w].perSlot.resize(slots.size());
                for (auto &slotLane : (*nextLanes)[w].perSlot) {
                    slotLane.pool = std::make_unique<MockLanePool>(MockLanePool{poolGen, 0u, w});
                }
            }
            lanes              = std::move(nextLanes);
            lastWorkerCount    = workerCount;
            lastPoolGeneration = poolGen;
        }

        bool AllocateContextUploadRing(uint64_t bytes, bool /*countAsNativeCreate*/) noexcept
        {
            auto storage = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(bytes), 0u);
            auto buf     = std::make_shared<MockBuffer>();
            buf->desc.size          = bytes;
            buf->desc.usage         = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE |
                                      BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX;
            buf->desc.memory        = MemoryType::CPU_TO_GPU;
            buf->storage            = storage;
            buf->internalUploadPage = true;

            const BufferHandle newHandle = backend.buffers.AllocateShared(std::move(buf));
            if (!newHandle.IsValid()) {
                return false;
            }

            if (uploadRingHandle.IsValid()) {
                if (uploadRingActiveBytes > 0u) {
                    uint64_t retireValue = uploadRingLastUsedValue;
                    for (const auto &sp : uploadRingSpans) {
                        if (sp.timelineValue > retireValue) {
                            retireValue = sp.timelineValue;
                        }
                    }
                    uploadRingRetiredEntries.push_back(MockRetiredUploadRing{retireValue, uploadRingActiveBytes});
                    uploadRingRetiredBytes += uploadRingActiveBytes;
                }
                BufferHandle oldHandle  = uploadRingHandle;
                auto         oldStorage = std::move(uploadRingStorage);
                RetireSet    retire;
                if (uploadRingLastUsedValue > 0u) {
                    retire.points.push_back(SyncPoint{timelineId, uploadRingLastUsedValue});
                }
                MockRenderBackend *bPtr = &backend;
                backend.EnqueueRetire(std::move(retire), [bPtr, oldHandle, oldStorage = std::move(oldStorage)]() mutable {
                    (void)bPtr->buffers.Take(oldHandle);
                    oldStorage.reset();
                });
            }

            uploadRingHandle        = newHandle;
            uploadRingStorage       = std::move(storage);
            uploadRingCapacity      = bytes;
            uploadRingHead          = 0u;
            uploadRingTail          = 0u;
            uploadRingActiveBytes   = 0u;
            uploadRingLastUsedValue = 0u;
            uploadRingSpans.clear();
            ++uploadRingId;
            return true;
        }

        void ReclaimUploadRing() noexcept
        {
            const uint64_t completed = CompletedValue();
            while (!uploadRingSpans.empty() && uploadRingSpans.front().timelineValue <= completed) {
                const uint64_t spanBytes = uploadRingSpans.front().endOffset - uploadRingSpans.front().startOffset;
                uploadRingActiveBytes    = uploadRingActiveBytes >= spanBytes ? (uploadRingActiveBytes - spanBytes) : 0u;
                uploadRingSpans.pop_front();
            }
            if (uploadRingSpans.empty()) {
                uploadRingHead        = 0u;
                uploadRingTail        = 0u;
                uploadRingActiveBytes = 0u;
            } else {
                uploadRingHead = uploadRingSpans.front().startOffset;
            }
            size_t writeIdx = 0u;
            for (size_t i = 0; i < uploadRingRetiredEntries.size(); ++i) {
                if (uploadRingRetiredEntries[i].lastUsedValue <= completed) {
                    const uint64_t bytes   = uploadRingRetiredEntries[i].allocatedBytes;
                    uploadRingRetiredBytes = uploadRingRetiredBytes >= bytes ? (uploadRingRetiredBytes - bytes) : 0u;
                } else {
                    uploadRingRetiredEntries[writeIdx++] = uploadRingRetiredEntries[i];
                }
            }
            uploadRingRetiredEntries.resize(writeIdx);
        }

        std::optional<uint64_t> TryPlaceUploadRing(uint64_t size, uint64_t alignment) const noexcept
        {
            if (size > uploadRingCapacity) {
                return std::nullopt;
            }
            if (uploadRingSpans.empty()) {
                const uint64_t off = AlignUpU64(0u, alignment);
                return (off <= uploadRingCapacity && size <= uploadRingCapacity - off) ? std::optional<uint64_t>(off) : std::nullopt;
            }
            if (uploadRingTail >= uploadRingHead) {
                const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
                if (alignedTail <= uploadRingCapacity && size <= uploadRingCapacity - alignedTail) {
                    return alignedTail;
                }
                const uint64_t wrapped = AlignUpU64(0u, alignment);
                if (wrapped <= uploadRingHead && size <= uploadRingHead - wrapped) {
                    return wrapped;
                }
                return std::nullopt;
            }
            const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
            if (alignedTail <= uploadRingHead && size <= uploadRingHead - alignedTail) {
                return alignedTail;
            }
            return std::nullopt;
        }

        std::variant<FrameError, std::unique_ptr<MockRecordedFrame>>
        BuildRecordedFromBatch(ParallelEncodeBatch &batch, uint32_t workersUsed, const ContextSlot &s) const noexcept
        {
            auto rec                               = std::make_unique<MockRecordedFrame>();
            rec->identity                          = batch.plan->identity;
            rec->SetOwnerToken(this);
            rec->hasReceipt                        = true;
            rec->receipt                           = {batch.plan->graph, batch.plan->analysis.livePasses};
            rec->borrower                          = batch.plan->borrower;
            rec->stateChanges                      = batch.plan->stateChanges;
            rec->telemetry                         = BuildMockTelemetry(*batch.plan->graph, batch.plan->analysis, batch.aliasing, workersUsed);
            rec->telemetry.encodeTasks             = static_cast<uint32_t>(batch.plan->analysis.livePasses.size());
            rec->telemetry.encodeBatches           = std::max<uint32_t>(1u, workersUsed);
            rec->telemetry.nativeObjectsCreated    = batch.plan->nativeCreated;
            rec->telemetry.bindingGroupCacheHits   = batch.plan->bindingGroupHits;
            rec->telemetry.bindingGroupCacheMisses = batch.plan->bindingGroupMisses;
            rec->telemetry.ringHighWaterBytes      = uploadRingHighWaterBytes;
            rec->telemetry.uploadPayloadBytes      = s.slotUploadPayload;
            rec->telemetry.uploadCopyBytes         = s.slotUploadCopy;
            rec->telemetry.resourceDescriptorsUsed = batch.plan->transientDescsUsed;
            return rec;
        }

        void ApplyTrackedCompletions(const MockRecordedFrame &rec, uint64_t serial) noexcept
        {
            if (!rec.stateChanges) {
                return;
            }
            const auto &sc = *static_cast<const MockStateChanges *>(rec.stateChanges.get());
            for (const auto &bc : sc.buffers) {
                if (const auto it = trackedBuffers.find(bc.handle); it != trackedBuffers.end()) {
                    if (it->second.pending > 0u) {
                        --it->second.pending;
                    }
                    if (serial > it->second.snapshot.completedSerial) {
                        it->second.snapshot.completed       = bc.final;
                        it->second.snapshot.completedSerial = serial;
                    }
                    if (it->second.pending == 0u && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial &&
                        (it->second.destroyed || !backend.buffers.Lookup(bc.handle))) {
                        trackedBuffers.erase(it);
                    }
                }
            }
            for (const auto &ic : sc.images) {
                if (const auto it = trackedImages.find(ic.handle); it != trackedImages.end()) {
                    if (it->second.pending > 0u) {
                        --it->second.pending;
                    }
                    if (serial > it->second.snapshot.completedSerial) {
                        it->second.snapshot.completed         = ic.final;
                        it->second.snapshot.completedContents = ic.contents;
                        it->second.snapshot.completedSerial   = serial;
                    }
                    if (it->second.pending == 0u && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial &&
                        (it->second.destroyed || !backend.images.Lookup(ic.handle))) {
                        trackedImageSubresources -= it->second.subresourceCount;
                        trackedImages.erase(it);
                    }
                }
            }
        }

        void PruneDestroyedTracked() noexcept
        {
            for (auto it = trackedBuffers.begin(); it != trackedBuffers.end();) {
                const auto &tracked = it->second;
                const bool  idle    = (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial);
                if (idle && (tracked.destroyed || !backend.buffers.Lookup(it->first))) {
                    it = trackedBuffers.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = trackedImages.begin(); it != trackedImages.end();) {
                const auto &tracked = it->second;
                const bool  idle    = (tracked.pending == 0u && tracked.snapshot.acceptedSerial == tracked.snapshot.completedSerial);
                if (idle && (tracked.destroyed || !backend.images.Lookup(it->first))) {
                    trackedImageSubresources -= tracked.subresourceCount;
                    it = trackedImages.erase(it);
                } else {
                    ++it;
                }
            }
        }

        void RetireSlotPresents(ContextSlot &s) noexcept
        {
            for (const auto &p : s.pendingPresents) {
                if (const auto surf = backend.surfaces.Lookup(p.surface)) {
                    ImageHandle imgHandle;
                    {
                        std::lock_guard slock(surf->mutex);
                        for (auto it = surf->activeAcquires.begin(); it != surf->activeAcquires.end(); ++it) {
                            if (it->acquireSerial == p.acquireSerial) {
                                imgHandle = it->imageHandle;
                                surf->activeAcquires.erase(it);
                                break;
                            }
                        }
                    }
                    if (imgHandle.IsValid()) {
                        (void)backend.images.Take(imgHandle);
                    }
                }
            }
            s.pendingPresents.clear();
        }

        void DrainAllContextJobs() noexcept
        {
            for (auto &s : slots) {
                if (s.parallelBatch) {
                    s.parallelBatch->cancelled.store(true, std::memory_order_release);
                    DrainParallelBatch(s.parallelBatch);
                    s.parallelBatch->plan.reset();
                    s.parallelBatch->profile.reset();
                    s.parallelBatch->lanesPin.reset();
                    s.parallelBatch.reset();
                }
            }
        }

        struct MockRetiredUploadRing {
            uint64_t lastUsedValue  = 0;
            uint64_t allocatedBytes = 0;
        };

        MockRenderBackend               &backend;
        TimelineId                       timelineId = INVALID_TIMELINE_ID;
        uint16_t                         contextTag = 0;
        FrameContextInit                 initInfo;
        std::shared_ptr<SharedSyncState> shared       = std::make_shared<SharedSyncState>(backend.timelines, timelineId);
        bool                             gpuProfiling = false;
        uint32_t                         slotCursor           = 0u;
        uint64_t                         recordingId          = 0u;
        uint64_t                         sessionId            = 0u;
        std::vector<ContextSlot>         slots;

        // Persistent per-context upload ring state.
        BufferHandle                          uploadRingHandle;
        std::shared_ptr<std::vector<uint8_t>> uploadRingStorage;
        uint64_t                              uploadRingCapacity       = 0u;
        uint64_t                              uploadRingMaxCapacity    = 0u;
        uint64_t                              uploadRingHead           = 0u;
        uint64_t                              uploadRingTail           = 0u;
        uint64_t                              uploadRingActiveBytes    = 0u;
        uint64_t                              uploadRingRetiredBytes   = 0u;
        uint64_t                              uploadRingHighWaterBytes = 0u;
        uint64_t                              uploadRingLastUsedValue  = 0u;
        uint64_t                              uploadRingId             = 0u;
        std::deque<MockContextUploadSpan>     uploadRingSpans;
        std::vector<MockRetiredUploadRing>    uploadRingRetiredEntries;

        // Per-worker ParallelLanes + coordinator lane (last entry).
        std::shared_ptr<std::vector<ParallelLane<MockLanePool, uint32_t>>> lanes;
        uint32_t                                                           lastWorkerCount    = 0u;
        uint64_t                                                           lastPoolGeneration = 0u;
        uint32_t                                                           laneRebuildCount   = 0u;

        // Stream-owned persistent state tracking & readbacks.
        std::unordered_map<BufferHandle, TrackedBufferEntry, BackendHandleHash<BufferHandleTag>> trackedBuffers;
        std::unordered_map<ImageHandle, TrackedImageEntry, BackendHandleHash<ImageHandleTag>>    trackedImages;
        uint32_t                                                                                 trackedImageSubresources = 0u;
        std::vector<CompletedReadback>                                                           readyReadbacks;
    };

    // ---- MockRenderBackend ----

    MockRenderBackend::MockRenderBackend(MockRenderBackendConfig cfg)
        : config(std::move(cfg))
        , autoCompleteFrames(config.autoCompleteOnSubmit)
        , autoCompleteUploadsFlag(config.autoCompleteUploads)
        , uploadQueuePolicy(static_cast<uint8_t>(IsValidUploadQueuePolicy(config.uploadQueuePolicy) ? config.uploadQueuePolicy : UploadQueuePolicy::AUTO))
        , aliasingMode(static_cast<uint8_t>(IsValidTransientAliasingMode(config.transientAliasingMode) ? config.transientAliasingMode : TransientAliasingMode::HEAP))
        , region2BgAllocator(0u, std::max<uint32_t>(1u, config.persistentBindingGroupDescriptors))
        , region2SamplerAllocator(0u, std::max<uint32_t>(1u, config.persistentSamplerTableDescriptors))
        , bindingGroupCache(
              config.persistentBindingGroupDescriptors,
              [this](MockBindingGroupBlock &blk) {
                  std::lock_guard lock(region2AllocMutex);
                  region2BgAllocator.Free(blk.offset, blk.blockSize);
              })
        , samplerTableCache(
              config.persistentSamplerTableDescriptors,
              [this](MockBindingGroupBlock &blk) {
                  std::lock_guard lock(region2AllocMutex);
                  region2SamplerAllocator.Free(blk.offset, blk.blockSize);
              })
    {
        if (config.inflightFrames == 0u) {
            config.inflightFrames = 1u;
        }
        if (config.maxFrameContexts == 0u) {
            config.maxFrameContexts = 1u;
        }
        ApplyCapabilityOverrides();
        bindless.Reset(config.capabilities.maxBindlessResources, config.capabilities.maxBindlessSamplers);
        uploadTimelineId = timelines.RegisterTimeline();

        uploadRingCapacity = std::max<uint64_t>(config.deviceUploadRingBytes, kMockUploadRingBaseAlignment);
        uint64_t ringAllocBytes = uploadRingCapacity;
        (void)CheckedAddU64(uploadRingCapacity, kMockUploadRingBaseAlignment - 1u, ringAllocBytes);
        uploadRingStorage    = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(ringAllocBytes), 0u);
        uploadRingBaseOffset = ComputeAlignedBaseOffset(uploadRingStorage->data(), kMockUploadRingBaseAlignment);
    }

    MockRenderBackend::~MockRenderBackend()
    {
        for (int pass = 0; pass < 8; ++pass) {
            if (retireQueue.DrainAll() == 0u) {
                break;
            }
        }
        bindingGroupCache.Clear();
        samplerTableCache.Clear();
        {
            std::vector<std::pair<uint64_t, std::function<void()>>> droppedListeners;
            {
                std::lock_guard lock(uploadNotifyMutex);
                droppedListeners.swap(uploadCompletionListeners);
            }
        }
        buffers.Clear();
        images.Clear();
        samplers.Clear();
        shaders.Clear();
        surfaces.Clear();
    }

    void MockRenderBackend::ApplyCapabilityOverrides() noexcept
    {
        if (config.forceDisableBindless) {
            config.capabilities.bindless             = BindlessCapability::NONE;
            config.capabilities.maxBindlessResources = 0u;
            config.capabilities.maxBindlessSamplers  = 0u;
        }
        if (config.forceDisableDepthStencilResolve) {
            config.capabilities.supportsDepthStencilResolve   = false;
            config.capabilities.supportedDepthResolveModeMask = 0u;
        }
        if (config.forceDisableResidencySet) {
            config.capabilities.supportsResidencySet = false;
        }
    }

    API MockRenderBackend::GetAPI() const noexcept
    {
        return config.api;
    }

    const AdapterInfo &MockRenderBackend::GetAdapterInfo() const noexcept
    {
        return config.adapter;
    }

    const BackendCapabilities &MockRenderBackend::GetCapabilities() const noexcept
    {
        return config.capabilities;
    }

    PixelFormatFeatureFlags MockRenderBackend::GetFormatFeatureFlags(PixelFormat format) const noexcept
    {
        if (format == PixelFormat::UNDEFINED || format >= PixelFormat::MAX) {
            return {};
        }
        if (format == PixelFormat::D32) {
            return PixelFormatFeatureFlagBit::DEPTH_STENCIL | PixelFormatFeatureFlagBit::SAMPLE;
        }
        return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::BLEND | PixelFormatFeatureFlagBit::SAMPLE |
               PixelFormatFeatureFlagBit::SAMPLE_FILTER | PixelFormatFeatureFlagBit::STORAGE;
    }

    FrameError MockRenderBackend::MakeDeviceLostError() const
    {
        std::lock_guard lock(deviceLostReasonMutex);
        return FrameError{FrameErrorCode::DEVICE_LOST, deviceLostReason.empty() ? "Mock device lost" : deviceLostReason};
    }

    std::variant<FrameError, BufferHandle> MockRenderBackend::CreateBuffer(const BackendBufferDesc &desc) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (!desc.size || !desc.usage || !IsValidMemoryType(desc.memory)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock buffer descriptor"};
        }
        auto buf            = std::make_shared<MockBuffer>();
        buf->desc           = desc;
        buf->desc.debugName = nullptr;
        buf->storage        = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(std::min<uint64_t>(desc.size, GetMockStorageCapBytes())), 0u);
        const auto handle   = buffers.AllocateShared(std::move(buf));
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Mock buffer handle table exhausted"};
        }
        return handle;
    }

    FrameOperationResult MockRenderBackend::DestroyBuffer(BufferHandle handle) noexcept
    {
        bool rejectedInternal = false;
        auto removed          = buffers.TakeIf(
            handle, [](const MockBuffer &b) noexcept { return !b.internalUploadPage; }, &rejectedInternal);
        if (rejectedInternal) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot destroy backend-owned frame upload buffer"};
        }
        if (!removed) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle"};
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        const auto rec = buffers.Lookup(handle);
        if (!rec) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle"};
        }
        if (rec->desc.memory == MemoryType::GPU_ONLY) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer requires host-visible memory"};
        }
        if (offset > rec->desc.size || data.size() > rec->desc.size - offset) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer range exceeds buffer bounds"};
        }
        if (!data.empty() && rec->storage && offset < rec->storage->size()) {
            std::lock_guard wlock(rec->writeMutex);
            const size_t    copyBytes = static_cast<size_t>(std::min<uint64_t>(data.size(), rec->storage->size() - offset));
            std::memcpy(rec->storage->data() + offset, data.data(), copyBytes);
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageHandle> MockRenderBackend::CreateImage(const BackendImageDesc &desc) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !IsValidSampleCount(desc.samples) || !desc.extent.width || !desc.extent.height ||
            !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers || !desc.usage) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock image descriptor"};
        }
        const uint64_t bytes = ComputeImageStorageBytes(desc);
        if (!bytes) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mock image has zero footprint"};
        }
        auto img            = std::make_shared<MockImage>();
        img->desc           = desc;
        img->desc.debugName = nullptr;
        img->storage.assign(static_cast<size_t>(std::min<uint64_t>(bytes, GetMockStorageCapBytes())), 0u);
        const auto handle   = images.AllocateShared(std::move(img));
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Mock image handle table exhausted"};
        }
        return handle;
    }

    FrameOperationResult MockRenderBackend::DestroyImage(ImageHandle handle) noexcept
    {
        bool rejectedSurface = false;
        auto removed         = images.TakeIf(
            handle, [](const MockImage &img) noexcept { return !img.surfaceOwned; }, &rejectedSurface);
        if (rejectedSurface) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Surface-owned image must be retired via Submit or AbandonSurface"};
        }
        if (!removed) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale image handle"};
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SamplerHandle> MockRenderBackend::CreateSampler(const BackendSamplerDesc &desc) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (!IsValidSamplerDesc(desc)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock sampler descriptor"};
        }
        auto       rec    = std::make_shared<MockSampler>(MockSampler{desc});
        const auto handle = samplers.AllocateShared(std::move(rec));
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Mock sampler handle table exhausted"};
        }
        return handle;
    }

    FrameOperationResult MockRenderBackend::DestroySampler(SamplerHandle handle) noexcept
    {
        auto removed = samplers.Take(handle);
        if (!removed) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale sampler handle"};
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ShaderHandle> MockRenderBackend::CreateShader(const BackendShaderDesc &desc) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (desc.stages.empty() || desc.stages.size() > 2u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader requires 1 or 2 stage artifacts"};
        }

        ShaderReflection merged;
        std::string      error;
        uint64_t         generation  = 0u;
        const bool       hasExplicit = HasExplicitReflection(desc.reflection);
        for (const auto &stage : desc.stages) {
            if (!stage) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader stage artifact is null"};
            }
            generation ^= stage->artifactId + 0x9e3779b97f4a7c15ull + (generation << 6) + (generation >> 2);
            if (!hasExplicit && HasExplicitReflection(stage->reflection)) {
                ShaderReflection stageRefl = stage->reflection;
                NormalizeMockReflection(stageRefl, std::span<const ShaderStageArtifactPtr>(&stage, 1));
                if (!MergeShaderReflections(stageRefl, merged, error)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
                }
            }
        }
        if (hasExplicit) {
            merged = desc.reflection;
            NormalizeMockReflection(merged, desc.stages);
        }

        if (desc.specialization) {
            std::set<std::pair<ShaderStageFlagBit, uint32_t>> seenSpecs;
            for (const auto &entry : desc.specialization->entries) {
                if (entry.type >= ShaderVariantType::END || !seenSpecs.emplace(entry.stage, entry.id).second ||
                    (entry.type == ShaderVariantType::BOOL && entry.value > 1)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate shader specialization entry"};
                }
                bool stageHasBindings = false;
                bool matched          = false;
                for (const auto &stage : desc.stages) {
                    if (stage->identity.stage != entry.stage) {
                        continue;
                    }
                    if (!stage->variantBindings.empty()) {
                        stageHasBindings = true;
                    }
                    for (const auto &vb : stage->variantBindings) {
                        if (vb.lowering == ShaderVariantLowering::NATIVE && vb.nativeId == entry.id && vb.type == entry.type && vb.key == entry.key) {
                            matched = true;
                        }
                    }
                }
                if (stageHasBindings && !matched) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Specialization entry does not match stage variant declaration"};
                }
                generation ^= (static_cast<uint64_t>(entry.id) << 32) ^ static_cast<uint64_t>(entry.value) ^ (static_cast<uint64_t>(entry.stage) << 16);
            }
        }

        std::set<std::pair<uint32_t, uint32_t>> seenPolicies;
        for (const auto &policy : desc.bindingPolicies) {
            auto found = std::find_if(merged.resources.begin(), merged.resources.end(),
                                      [&](const auto &r) { return r.set == policy.set && r.binding == policy.binding; });
            const bool validUniform =
                policy.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC &&
                found != merged.resources.end() &&
                (found->type == ShaderResourceType::UNIFORM_BUFFER || (hasExplicit && found->type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC));
            const bool validStorage =
                policy.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC &&
                found != merged.resources.end() &&
                (found->type == ShaderResourceType::STORAGE_BUFFER || (hasExplicit && found->type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC));
            if (!seenPolicies.emplace(policy.set, policy.binding).second || (!validUniform && !validStorage)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate dynamic binding policy"};
            }
            found->type = policy.type;
            auto foundDecl = std::find_if(merged.declarations.begin(), merged.declarations.end(),
                                          [&](const auto &r) { return r.set == policy.set && r.binding == policy.binding; });
            if (foundDecl != merged.declarations.end()) {
                foundDecl->type = policy.type;
            }
        }

        ShaderParameterTable table;
        const uint64_t       fp = ShaderReflectionFingerprint(merged);
        generation ^= fp;
        if (HasExplicitReflection(merged)) {
            if (!ValidateShaderReflection(merged, error)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
            }
            if (!BuildShaderParameterTable(merged, generation ? generation : 1u, desc.parameterAliases, table, error)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
            }
        } else {
            table.generation = generation ? generation : 1u;
            table.aliases    = desc.parameterAliases;
        }

        auto shader         = std::make_shared<MockShader>();
        shader->fingerprint = fp ? fp : (generation ? generation : 1u);
        shader->reflection  = std::make_shared<const ShaderReflection>(std::move(merged));
        shader->parameters  = std::make_shared<const ShaderParameterTable>(std::move(table));
        const auto handle   = shaders.AllocateShared(std::move(shader));
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Mock shader handle table exhausted"};
        }
        return handle;
    }

    FrameOperationResult MockRenderBackend::DestroyShader(ShaderHandle handle) noexcept
    {
        auto removed = shaders.Take(handle);
        if (!removed) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale shader handle"};
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            removed.reset();
        } else {
            EnqueueRetire(std::move(retire), [rec = std::move(removed)]() mutable { rec.reset(); });
        }
        return FrameOperationComplete{};
    }

    std::optional<BackendBufferDesc> MockRenderBackend::GetBufferDesc(BufferHandle handle) const noexcept
    {
        const auto rec = buffers.Lookup(handle);
        return rec ? std::optional<BackendBufferDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendImageDesc> MockRenderBackend::GetImageDesc(ImageHandle handle) const noexcept
    {
        const auto rec = images.Lookup(handle);
        return rec ? std::optional<BackendImageDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendSamplerDesc> MockRenderBackend::GetSamplerDesc(SamplerHandle handle) const noexcept
    {
        const auto rec = samplers.Lookup(handle);
        return rec ? std::optional<BackendSamplerDesc>(rec->desc) : std::nullopt;
    }

    std::shared_ptr<const ShaderReflection> MockRenderBackend::GetShaderReflection(ShaderHandle handle) const noexcept
    {
        const auto rec = shaders.Lookup(handle);
        return rec ? rec->reflection : nullptr;
    }

    std::shared_ptr<const ShaderParameterTable> MockRenderBackend::GetShaderParameterTable(ShaderHandle handle) const noexcept
    {
        const auto rec = shaders.Lookup(handle);
        return rec ? rec->parameters : nullptr;
    }

    std::variant<FrameError, SurfaceHandle> MockRenderBackend::CreateSurface(const BackendSurfaceDesc &desc) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (!desc.width || !desc.height || !desc.imageCount || desc.preferredFormat == PixelFormat::UNDEFINED ||
            desc.preferredFormat >= PixelFormat::MAX) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock surface descriptor"};
        }
        auto surf               = std::make_shared<MockSurface>();
        surf->desc              = desc;
        surf->revision          = 1u;
        surf->nextAcquireSerial = 1u;
        const auto handle       = surfaces.AllocateShared(std::move(surf));
        if (!handle.IsValid()) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Mock surface handle table exhausted"};
        }
        return handle;
    }

    SurfaceQueryResult MockRenderBackend::QuerySurface(SurfaceHandle handle) const noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        }
        const auto surf = surfaces.Lookup(handle);
        if (!surf) {
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        }
        std::lock_guard slock(surf->mutex);
        return {{PresentationStatus::READY, {}},
                {{surf->desc.width, surf->desc.height}, surf->desc.preferredFormat, SurfaceTransform::IDENTITY, surf->revision}};
    }

    SurfaceAcquireResult MockRenderBackend::AcquireSurface(SurfaceHandle handle, uint64_t /*timeoutNs*/) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        }
        const auto surf = surfaces.Lookup(handle);
        if (!surf) {
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        }

        std::lock_guard slock(surf->mutex);
        if (surf->activeAcquires.size() >= surf->desc.imageCount) {
            return {{PresentationStatus::BUSY, {}}, {}};
        }

        const uint64_t acqSerial = surf->nextAcquireSerial++;
        auto           img       = std::make_shared<MockImage>();
        img->desc.imageType       = ImageType::IMAGE_2D;
        img->desc.format          = surf->desc.preferredFormat;
        img->desc.extent          = {surf->desc.width, surf->desc.height, 1u};
        img->desc.mipLevels       = 1u;
        img->desc.arrayLayers     = 1u;
        img->desc.samples         = SampleCount::X1;
        img->desc.usage           = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
        img->desc.memory          = MemoryType::GPU_ONLY;
        img->surfaceOwned         = true;
        img->surfaceHandle        = handle;
        img->surfaceAcquireSerial = acqSerial;
        const uint64_t bytes      = ComputeImageStorageBytes(img->desc);
        img->storage.assign(static_cast<size_t>(std::min<uint64_t>(bytes, 4ull * 1024 * 1024)), 0u);

        Image::Descriptor rhiDesc{};
        rhiDesc.imageType   = img->desc.imageType;
        rhiDesc.format      = img->desc.format;
        rhiDesc.extent      = img->desc.extent;
        rhiDesc.mipLevels   = img->desc.mipLevels;
        rhiDesc.arrayLayers = img->desc.arrayLayers;
        rhiDesc.samples     = img->desc.samples;
        rhiDesc.usage       = img->desc.usage;
        rhiDesc.memory      = img->desc.memory;

        const ImageHandle imgHandle = images.AllocateShared(std::move(img));
        surf->activeAcquires.push_back({acqSerial, imgHandle, false});

        AcquiredSurfaceImage out{};
        out.acquireSerial = acqSerial;
        out.image         = imgHandle;
        out.descriptor    = rhiDesc;
        out.extent        = {surf->desc.width, surf->desc.height};
        out.format        = surf->desc.preferredFormat;
        out.transform     = SurfaceTransform::IDENTITY;
        out.revision      = surf->revision;
        return {{PresentationStatus::READY, {}}, out};
    }

    FrameOperationResult MockRenderBackend::AbandonSurface(SurfaceHandle handle, uint64_t acquireSerial) noexcept
    {
        const auto surf = surfaces.Lookup(handle);
        if (!surf) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle"};
        }
        ImageHandle imgHandle;
        {
            std::lock_guard slock(surf->mutex);
            const auto      it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                                              [&](const MockSurfaceAcquire &a) { return a.acquireSerial == acquireSerial; });
            if (it == surf->activeAcquires.end()) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown surface acquire serial"};
            }
            if (it->submitted) {
                return FrameError{FrameErrorCode::INVALID_STATE, "Cannot abandon already-submitted surface acquire"};
            }
            imgHandle = it->imageHandle;
            surf->activeAcquires.erase(it);
        }
        if (imgHandle.IsValid()) {
            (void)images.Take(imgHandle);
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (!width || !height) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Surface dimensions must be nonzero"};
        }
        const auto surf = surfaces.Lookup(handle);
        if (!surf) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle"};
        }
        std::lock_guard slock(surf->mutex);
        if (!surf->activeAcquires.empty()) {
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot resize surface with active acquired images"};
        }
        surf->desc.width  = width;
        surf->desc.height = height;
        ++surf->revision;
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::DestroySurface(SurfaceHandle handle) noexcept
    {
        auto removed = surfaces.Take(handle);
        if (!removed) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle"};
        }
        std::lock_guard slock(removed->mutex);
        for (const auto &acq : removed->activeAcquires) {
            (void)images.Take(acq.imageHandle);
        }
        removed->activeAcquires.clear();
        return FrameOperationComplete{};
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (config.capabilities.bindless == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported"};
        }
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        }
        const auto rec = images.Lookup(image);
        if (!rec) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale image handle"};
        }
        if (rec->surfaceOwned) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Surface-owned image cannot be registered in bindless table"};
        }
        const ImageUsageFlagBit requiredUsage =
            kind == BindlessResourceKind::STORAGE_IMAGE ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED;
        if (!rec->desc.usage.TestBit(requiredUsage)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image lacks required SAMPLED or STORAGE usage"};
        }
        return bindless.Allocate(kind, (static_cast<uint64_t>(image.generation) << 32) | image.index);
    }

    std::variant<FrameError, BindlessHandle>
    MockRenderBackend::RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (config.capabilities.bindless == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported"};
        }
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        }
        const auto rec = buffers.Lookup(buffer);
        if (!rec) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle"};
        }
        const BufferUsageFlagBit requiredUsage =
            kind == BindlessResourceKind::UNIFORM_BUFFER ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE;
        if (!rec->desc.usage.TestBit(requiredUsage)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer lacks required UNIFORM or STORAGE usage"};
        }
        if (offset > rec->desc.size || (range != 0u && range > rec->desc.size - offset) || (range == 0u && offset == rec->desc.size)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset/range exceeds buffer bounds"};
        }
        return bindless.Allocate(kind, (static_cast<uint64_t>(buffer.generation) << 32) | buffer.index);
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessSampler(SamplerHandle sampler) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (config.capabilities.bindless == BindlessCapability::NONE) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Bindless is disabled or unsupported"};
        }
        if (!samplers.Lookup(sampler)) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale sampler handle"};
        }
        return bindless.Allocate(BindlessResourceKind::SAMPLER, (static_cast<uint64_t>(sampler.generation) << 32) | sampler.index);
    }

    FrameOperationResult MockRenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        auto res = bindless.BeginRetire(handle);
        if (std::holds_alternative<FrameError>(res)) {
            return res;
        }
        auto retire = CaptureRetireSet();
        if (IsRetired(retire)) {
            bindless.FinishRetire(handle.kind, handle.index);
        } else {
            const auto     kind  = handle.kind;
            const uint32_t index = handle.index;
            EnqueueRetire(std::move(retire), [this, kind, index]() { bindless.FinishRetire(kind, index); });
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, std::unique_ptr<IFrameContext>>
    MockRenderBackend::CreateFrameContext(const FrameContextInit &init) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (auto err = ValidateFrameContextInit(init)) {
            return std::move(*err);
        }
        uint32_t active = activeFrameContexts.load(std::memory_order_acquire);
        for (;;) {
            if (active >= config.maxFrameContexts) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Maximum concurrent IFrameContext limit reached"};
            }
            if (activeFrameContexts.compare_exchange_weak(active, active + 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }
        const TimelineId tid = timelines.RegisterTimeline();
        if (tid == INVALID_TIMELINE_ID) {
            activeFrameContexts.fetch_sub(1u, std::memory_order_acq_rel);
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "TimelineRegistry exhausted"};
        }
        return std::unique_ptr<IFrameContext>(std::make_unique<MockFrameContext>(*this, tid, init));
    }

    void MockRenderBackend::ReclaimUploadRingLocked() noexcept
    {
        const uint64_t completed = timelines.GetCompleted(uploadTimelineId);
        while (!uploadRingSpans.empty()) {
            const auto &front = uploadRingSpans.front();
            const bool  done  = front.released || (front.timelineValue > 0u && front.timelineValue <= completed);
            if (!done) {
                break;
            }
            uploadRingSpans.pop_front();
        }
        if (uploadRingSpans.empty()) {
            uploadRingHead = 0u;
            uploadRingTail = 0u;
        } else {
            uploadRingHead = uploadRingSpans.front().startOffset;
        }
    }

    std::optional<uint64_t> MockRenderBackend::TryPlaceUploadRingLocked(uint64_t size, uint64_t alignment) const noexcept
    {
        if (size > uploadRingCapacity) {
            return std::nullopt;
        }
        if (uploadRingSpans.empty()) {
            const uint64_t off = AlignUpU64(0u, alignment);
            return (off <= uploadRingCapacity && size <= uploadRingCapacity - off) ? std::optional<uint64_t>(off) : std::nullopt;
        }
        if (uploadRingTail >= uploadRingHead) {
            const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
            if (alignedTail <= uploadRingCapacity && size <= uploadRingCapacity - alignedTail) {
                return alignedTail;
            }
            const uint64_t wrapped = AlignUpU64(0u, alignment);
            if (wrapped <= uploadRingHead && size <= uploadRingHead - wrapped) {
                return wrapped;
            }
            return std::nullopt;
        }
        const uint64_t alignedTail = AlignUpU64(uploadRingTail, alignment);
        if (alignedTail <= uploadRingHead && size <= uploadRingHead - alignedTail) {
            return alignedTail;
        }
        return std::nullopt;
    }

    uint64_t MockRenderBackend::GetMockStorageCapBytes() const noexcept
    {
        constexpr uint64_t kMinCap = 64ull * 1024ull * 1024ull;
        const uint64_t     ring2x  = (config.deviceUploadRingBytes > UINT64_MAX / 2u) ? UINT64_MAX : (config.deviceUploadRingBytes * 2u);
        const uint64_t     cap     = std::max<uint64_t>(config.maxUploadBytes, std::max<uint64_t>(ring2x, kMinCap));
        return std::min<uint64_t>(cap, static_cast<uint64_t>(std::numeric_limits<size_t>::max()));
    }

    std::variant<FrameError, UploadStaging> MockRenderBackend::AcquireUploadStaging(uint64_t size, uint64_t alignment) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (size == 0u || !IsPowerOfTwoU64(alignment)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload staging requires nonzero size and power-of-two alignment"};
        }

        if (alignment <= kMockUploadRingBaseAlignment) {
            std::lock_guard ulock(uploadStagingMutex);
            ReclaimUploadRingLocked();
            if (const auto off = TryPlaceUploadRingLocked(size, alignment)) {
                const uint64_t spanId    = nextRingSpanId++;
                const uint64_t token     = nextStagingToken++;
                const uint64_t absOffset = uploadRingBaseOffset + *off;
                uploadRingSpans.push_back(MockUploadRingSpan{spanId, *off, *off + size, 0u, false});
                uploadRingTail = *off + size;
                MockUploadStagingEntry entry{};
                entry.storage    = uploadRingStorage;
                entry.offset     = absOffset;
                entry.size       = size;
                entry.alignment  = alignment;
                entry.isOverflow = false;
                entry.ringSpanId = spanId;
                stagingEntries.emplace(token, std::move(entry));
                return UploadStaging{token, uploadRingStorage->data() + absOffset, size, alignment};
            }
        }

        // Dedicated overflow staging allocation outside locks with explicit alignment padding.
        const uint64_t effectiveAlign = std::max<uint64_t>(kMockUploadRingBaseAlignment, alignment);
        uint64_t       allocBytes     = 0u;
        if (!CheckedAddU64(size, effectiveAlign - 1u, allocBytes) ||
            allocBytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Overflow upload staging size exceeds addressable memory"};
        }
        auto           overflow   = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(allocBytes), 0u);
        const uint64_t baseOffset = ComputeAlignedBaseOffset(overflow->data(), effectiveAlign);
        uint8_t       *alignedPtr = overflow->data() + baseOffset;
        uint64_t       token      = 0u;
        {
            std::lock_guard ulock(uploadStagingMutex);
            token = nextStagingToken++;
            MockUploadStagingEntry entry{};
            entry.storage    = std::move(overflow);
            entry.offset     = baseOffset;
            entry.size       = size;
            entry.alignment  = alignment;
            entry.isOverflow = true;
            stagingEntries.emplace(token, std::move(entry));
        }
        return UploadStaging{token, alignedPtr, size, alignment};
    }

    FrameOperationResult MockRenderBackend::ReleaseUploadStaging(uint64_t stagingToken) noexcept
    {
        if (stagingToken == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload staging token must be nonzero"};
        }
        MockUploadStagingEntry removed;
        {
            std::lock_guard ulock(uploadStagingMutex);
            const auto      it = stagingEntries.find(stagingToken);
            if (it == stagingEntries.end()) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, consumed, or already-released upload staging token"};
            }
            removed = std::move(it->second);
            stagingEntries.erase(it);
            if (!removed.isOverflow) {
                for (auto &span : uploadRingSpans) {
                    if (span.id == removed.ringSpanId) {
                        span.released = true;
                        break;
                    }
                }
                ReclaimUploadRingLocked();
            }
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SyncPoint>
    MockRenderBackend::SubmitUploads(std::span<const UploadCommand> commands, QueueClass preferredQueue) noexcept
    {
        if (deviceLost.load(std::memory_order_acquire)) {
            return MakeDeviceLostError();
        }
        if (preferredQueue >= QueueClass::END) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid upload QueueClass"};
        }
        if (commands.empty()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload command list must not be empty"};
        }
        {
            std::lock_guard ilock(injectMutex);
            if (injectedUploadFailure) {
                auto err = std::move(*injectedUploadFailure);
                injectedUploadFailure.reset();
                return std::move(err);
            }
        }

        // 1. Validate every command before touching uploadTimeline or consuming staging tokens.
        std::unordered_map<uint64_t, MockUploadStagingEntry> tokenSnapshots;
        std::unordered_set<uint64_t>                         referencedTokens;
        {
            std::lock_guard ulock(uploadStagingMutex);
            for (const auto &cmd : commands) {
                if (!IsValidUploadCommandKind(cmd.kind)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid UploadCommandKind"};
                }
                if (cmd.stagingToken == 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "UploadCommand requires a valid staging token"};
                }
                if (cmd.byteSize == 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "UploadCommand byteSize must be nonzero"};
                }
                const auto it = stagingEntries.find(cmd.stagingToken);
                if (it == stagingEntries.end()) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "UploadCommand references unknown or consumed staging token"};
                }
                if (cmd.stagingOffset > it->second.size || cmd.byteSize > it->second.size - cmd.stagingOffset) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "UploadCommand staging slice exceeds staging bounds"};
                }
                if (!tokenSnapshots.contains(cmd.stagingToken)) {
                    tokenSnapshots.emplace(cmd.stagingToken, it->second);
                    referencedTokens.insert(cmd.stagingToken);
                }
            }
        }

        struct ValidatedMockUpload {
            UploadCommand                 cmd;
            std::shared_ptr<MockBuffer>   dstBuf;
            std::shared_ptr<MockImage>    dstImg;
            MockImageSubresourceLayout    subLayout;
            uint64_t                      tightRow = 0;
            uint64_t                      rows     = 0;
            uint64_t                      srcPitch = 0;
            MockUploadStagingEntry        staging;
        };
        std::vector<ValidatedMockUpload> validated;
        validated.reserve(commands.size());
        bool     hasImages           = false;
        bool     anyPreserveContents = false;
        uint64_t payloadBytes        = 0u;
        uint32_t bufCount            = 0u;
        uint32_t imgCount            = 0u;

        for (const auto &cmd : commands) {
            ValidatedMockUpload v{};
            v.cmd     = cmd;
            v.staging = tokenSnapshots.at(cmd.stagingToken);
            if (cmd.kind == UploadCommandKind::BUFFER) {
                const auto rec = buffers.Lookup(cmd.dstBuffer);
                if (!rec) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "UploadCommand references invalid or stale destination buffer"};
                }
                if (!rec->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_DST)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Destination buffer lacks TRANSFER_DST usage"};
                }
                if (cmd.dstOffset > rec->desc.size || cmd.byteSize > rec->desc.size - cmd.dstOffset) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer upload range exceeds destination buffer bounds"};
                }
                v.dstBuf = rec;
                ++bufCount;
                payloadBytes += cmd.byteSize;
            } else {
                hasImages = true;
                if (cmd.preserveContents) {
                    anyPreserveContents = true;
                }
                const auto rec = images.Lookup(cmd.dstImage);
                if (!rec) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "UploadCommand references invalid or stale destination image"};
                }
                if (!rec->desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Destination image lacks TRANSFER_DST usage"};
                }
                if (!ComputeImageSubresourceLayout(rec->desc, cmd.mipLevel, cmd.arrayLayer, v.subLayout)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload mip or arrayLayer out of bounds"};
                }
                if (!cmd.imageExtent.width || !cmd.imageExtent.height || !cmd.imageExtent.depth ||
                    cmd.imageOffset.x < 0 || cmd.imageOffset.y < 0 || cmd.imageOffset.z < 0 ||
                    static_cast<uint64_t>(cmd.imageOffset.x) + cmd.imageExtent.width > v.subLayout.width ||
                    static_cast<uint64_t>(cmd.imageOffset.y) + cmd.imageExtent.height > v.subLayout.height ||
                    static_cast<uint64_t>(cmd.imageOffset.z) + cmd.imageExtent.depth > v.subLayout.depth) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload offset/extent exceeds mip dimensions"};
                }
                if ((static_cast<uint32_t>(cmd.imageOffset.x) % v.subLayout.blockWidth) != 0u ||
                    (static_cast<uint32_t>(cmd.imageOffset.y) % v.subLayout.blockHeight) != 0u) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compressed image upload offset must be block-aligned"};
                }
                const uint64_t bx = (static_cast<uint64_t>(cmd.imageExtent.width) + v.subLayout.blockWidth - 1u) / v.subLayout.blockWidth;
                const uint64_t by = (static_cast<uint64_t>(cmd.imageExtent.height) + v.subLayout.blockHeight - 1u) / v.subLayout.blockHeight;
                if (!CheckedMulU64(bx, v.subLayout.blockSize, v.tightRow) || !CheckedMulU64(by, cmd.imageExtent.depth, v.rows)) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload size overflow"};
                }
                v.srcPitch = cmd.rowPitch ? static_cast<uint64_t>(cmd.rowPitch) : v.tightRow;
                if (cmd.rowPitch != 0u && cmd.rowPitch < v.tightRow) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload rowPitch is smaller than tight row size"};
                }
                uint64_t needed = 0u;
                if (v.rows > 0u) {
                    uint64_t strided = 0u;
                    if (!CheckedMulU64(v.rows - 1u, v.srcPitch, strided) || !CheckedAddU64(strided, v.tightRow, needed)) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload strided size overflow"};
                    }
                }
                if (cmd.byteSize < needed) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload byteSize is smaller than required image extent"};
                }
                v.dstImg = rec;
                ++imgCount;
                payloadBytes += cmd.byteSize;
            }
            validated.push_back(std::move(v));
        }

        const auto policy  = static_cast<UploadQueuePolicy>(uploadQueuePolicy.load(std::memory_order_acquire));
        const auto routing = DecideUploadQueue(config.api, policy, config.capabilities.isUMA, config.capabilities.supportsTransferQueue,
                                               preferredQueue, hasImages, anyPreserveContents);

        bool failExecution = false;
        {
            std::lock_guard ilock(injectMutex);
            failExecution                  = injectedUploadExecutionFailure;
            injectedUploadExecutionFailure = false;
        }

        // 2. Apply mock copies (zero-copy single staging pass: copyBytes == payloadBytes).
        if (!failExecution) {
            for (const auto &v : validated) {
                const uint8_t *srcBase = v.staging.storage->data() + v.staging.offset + v.cmd.stagingOffset;
                if (v.cmd.kind == UploadCommandKind::BUFFER) {
                    if (v.dstBuf && v.dstBuf->storage && v.cmd.byteSize > 0u && v.cmd.dstOffset < v.dstBuf->storage->size()) {
                        std::lock_guard wlock(v.dstBuf->writeMutex);
                        const size_t    len = static_cast<size_t>(std::min<uint64_t>(v.cmd.byteSize, v.dstBuf->storage->size() - v.cmd.dstOffset));
                        std::memcpy(v.dstBuf->storage->data() + v.cmd.dstOffset, srcBase, len);
                    }
                } else if (v.dstImg) {
                    std::lock_guard wlock(v.dstImg->writeMutex);
                    const uint64_t  by = (static_cast<uint64_t>(v.cmd.imageExtent.height) + v.subLayout.blockHeight - 1u) / v.subLayout.blockHeight;
                    const uint64_t  ox = static_cast<uint64_t>(v.cmd.imageOffset.x) / v.subLayout.blockWidth;
                    const uint64_t  oy = static_cast<uint64_t>(v.cmd.imageOffset.y) / v.subLayout.blockHeight;
                    for (uint32_t z = 0; z < v.cmd.imageExtent.depth; ++z) {
                        for (uint64_t row = 0; row < by; ++row) {
                            const uint64_t srcOff = (static_cast<uint64_t>(z) * by + row) * v.srcPitch;
                            const uint64_t dstZ   = static_cast<uint64_t>(v.cmd.imageOffset.z) + z;
                            const uint64_t dstOff =
                                v.subLayout.offset + (dstZ * v.subLayout.rowCount + (oy + row)) * v.subLayout.rowBytes + ox * v.subLayout.blockSize;
                            if (srcOff + v.tightRow <= v.cmd.byteSize && dstOff + v.tightRow <= v.dstImg->storage.size()) {
                                std::memcpy(v.dstImg->storage.data() + dstOff, srcBase + srcOff, static_cast<size_t>(v.tightRow));
                            }
                        }
                    }
                    // Bump bindingVersion on image upload so BindingGroupCache naturally misses on texture reload.
                    v.dstImg->bindingVersion.fetch_add(1u, std::memory_order_acq_rel);
                }
            }
        }

        // 3. Serialize timeline assignment under uploadSubmitMutex and record routing telemetry.
        uint64_t committedValue = 0u;
        bool     shouldNotify   = false;
        {
            std::lock_guard slock(uploadSubmitMutex);
            if (deviceLost.load(std::memory_order_acquire)) {
                return MakeDeviceLostError();
            }
            committedValue = timelines.AllocateValue(uploadTimelineId);
            totalUploadPayloadBytes.fetch_add(payloadBytes, std::memory_order_relaxed);
            totalUploadCopyBytes.fetch_add(payloadBytes, std::memory_order_relaxed);
            {
                std::lock_guard ustat(uploadStatusMutex);
                uploadRecords.push_back(MockUploadRecord{committedValue, preferredQueue, routing.useCopyQueue, routing.needsQfot,
                                                         routing.needsCrossQueue, payloadBytes, payloadBytes, bufCount, imgCount});
                if (failExecution) {
                    failedUploadValues.insert(committedValue);
                }
            }
            if (failExecution || ShouldAutoCompleteUploads()) {
                (void)timelines.AdvanceCompleted(uploadTimelineId, committedValue);
                shouldNotify = true;
            }
        }

        // 4. Consume staging tokens and retire overflow staging buffers on committed upload SyncPoint.
        std::vector<MockUploadStagingEntry> consumedOverflows;
        {
            std::lock_guard ulock(uploadStagingMutex);
            for (const uint64_t tok : referencedTokens) {
                const auto it = stagingEntries.find(tok);
                if (it == stagingEntries.end()) {
                    continue;
                }
                if (it->second.isOverflow) {
                    consumedOverflows.push_back(std::move(it->second));
                } else {
                    for (auto &span : uploadRingSpans) {
                        if (span.id == it->second.ringSpanId) {
                            span.timelineValue = committedValue;
                            break;
                        }
                    }
                }
                stagingEntries.erase(it);
            }
            ReclaimUploadRingLocked();
        }
        if (!consumedOverflows.empty()) {
            RetireSet retire;
            retire.points.push_back(SyncPoint{uploadTimelineId, committedValue});
            if (!IsRetired(retire)) {
                EnqueueRetire(std::move(retire), [entries = std::move(consumedOverflows)]() mutable { entries.clear(); });
            }
        }

        if (shouldNotify) {
            InvokeUploadNotify();
        }
        return SyncPoint{uploadTimelineId, committedValue};
    }

    UploadStatus MockRenderBackend::QueryUpload(SyncPoint point) const noexcept
    {
        if (!point.IsValid() || point.timeline != uploadTimelineId) {
            return UploadStatus::FAILED;
        }
        if (point.value > timelines.GetAllocated(uploadTimelineId)) {
            return UploadStatus::FAILED;
        }
        {
            std::lock_guard lock(uploadStatusMutex);
            if (failedUploadValues.contains(point.value)) {
                return UploadStatus::FAILED;
            }
        }
        return timelines.IsPointCompleted(point) ? UploadStatus::COMPLETE : UploadStatus::PENDING;
    }

    TimelineId MockRenderBackend::GetUploadTimelineId() const noexcept
    {
        return uploadTimelineId;
    }

    uint64_t MockRenderBackend::AddUploadCompletionListener(std::function<void()> callback)
    {
        if (!callback) {
            return 0u;
        }
        std::lock_guard lock(uploadNotifyMutex);
        const uint64_t  id = nextUploadListenerId++;
        if (nextUploadListenerId == 0u) {
            nextUploadListenerId = 1u;
        }
        uploadCompletionListeners.emplace_back(id, std::move(callback));
        return id;
    }

    void MockRenderBackend::RemoveUploadCompletionListener(uint64_t listenerId) noexcept
    {
        if (listenerId == 0u) {
            return;
        }
        std::function<void()> removed;
        {
            std::lock_guard lock(uploadNotifyMutex);
            for (auto it = uploadCompletionListeners.begin(); it != uploadCompletionListeners.end(); ++it) {
                if (it->first == listenerId) {
                    removed = std::move(it->second);
                    uploadCompletionListeners.erase(it);
                    break;
                }
            }
        }
    }

    void MockRenderBackend::InvokeUploadNotify() noexcept
    {
        std::vector<std::function<void()>> listeners;
        {
            std::lock_guard lock(uploadNotifyMutex);
            listeners.reserve(uploadCompletionListeners.size());
            for (const auto &entry : uploadCompletionListeners) {
                if (entry.second) {
                    listeners.push_back(entry.second);
                }
            }
        }
        for (const auto &listener : listeners) {
            listener();
        }
    }

    RetireSet MockRenderBackend::CaptureRetireSet() const noexcept
    {
        return timelines.CaptureRetireSet();
    }

    bool MockRenderBackend::IsRetired(const RetireSet &retireSet) const noexcept
    {
        return timelines.IsRetired(retireSet);
    }

    bool MockRenderBackend::IsPointCompleted(SyncPoint point) const noexcept
    {
        return timelines.IsPointCompleted(point);
    }

    void MockRenderBackend::EnqueueRetire(RetireSet retireSet, std::function<void()> releaser)
    {
        retireQueue.Enqueue(std::move(retireSet), std::move(releaser));
    }

    size_t MockRenderBackend::ReclaimRetired() noexcept
    {
        return retireQueue.Reclaim(timelines);
    }

    bool MockRenderBackend::SetTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        if (!IsValidTransientAliasingMode(mode)) {
            return false;
        }
        aliasingMode.store(static_cast<uint8_t>(mode), std::memory_order_release);
        return true;
    }

    TransientAliasingMode MockRenderBackend::GetTransientAliasingMode() const noexcept
    {
        return static_cast<TransientAliasingMode>(aliasingMode.load(std::memory_order_acquire));
    }

    void MockRenderBackend::WaitIdle() noexcept
    {
        CompleteAll();
        (void)ReclaimRetired();
    }

    std::optional<FrameError> MockRenderBackend::ClaimSurfaceOwner(MockSurface &surf, TimelineId contextTimeline) const noexcept
    {
        if (contextTimeline == INVALID_TIMELINE_ID) {
            return std::nullopt;
        }
        TimelineId expected = INVALID_TIMELINE_ID;
        if (surf.ownerTimeline.compare_exchange_strong(expected, contextTimeline, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return std::nullopt;
        }
        if (expected == contextTimeline) {
            return std::nullopt;
        }
        if (timelines.IsTerminated(expected)) {
            std::lock_guard slock(surf.mutex);
            if (surf.activeAcquires.empty()) {
                surf.ownerTimeline.store(contextTimeline, std::memory_order_release);
                return std::nullopt;
            }
        }
        return FrameError{FrameErrorCode::WRONG_CONTEXT, "Surface is owned by a different IFrameContext"};
    }

    void MockRenderBackend::RegisterContextCallbacks(ContextRegistryEntry entry)
    {
        std::lock_guard lock(contextsMutex);
        registeredContexts.push_back(std::move(entry));
    }

    void MockRenderBackend::UnregisterContext(TimelineId timelineId) noexcept
    {
        {
            std::lock_guard lock(contextsMutex);
            std::erase_if(registeredContexts, [&](const ContextRegistryEntry &e) { return e.timelineId == timelineId; });
        }
        timelines.MarkTerminated(timelineId);
        const uint32_t cur = activeFrameContexts.load(std::memory_order_acquire);
        if (cur > 0u) {
            activeFrameContexts.fetch_sub(1u, std::memory_order_acq_rel);
        }
    }

    bool MockRenderBackend::ShouldAutoCompleteUploads() const noexcept
    {
        return autoCompleteUploadsFlag.load(std::memory_order_acquire);
    }

    bool MockRenderBackend::ShouldAutoCompleteFrames() const noexcept
    {
        return autoCompleteFrames.load(std::memory_order_acquire);
    }

    void MockRenderBackend::RecordSubmittedFrame(MockSubmittedFrame item)
    {
        std::lock_guard lock(mutex);
        submittedFrames.push_back(item);
        if (item.serial > submittedSerial) {
            submittedSerial = item.serial;
        }
    }

    std::optional<FrameError> MockRenderBackend::TakeInjectedCompileFailure() noexcept
    {
        std::lock_guard lock(injectMutex);
        auto            out = std::move(injectedCompileFailure);
        injectedCompileFailure.reset();
        return out;
    }

    std::optional<FrameError> MockRenderBackend::TakeInjectedEncodeFailure() noexcept
    {
        std::lock_guard lock(injectMutex);
        auto            out = std::move(injectedEncodeFailure);
        injectedEncodeFailure.reset();
        return out;
    }

    std::optional<FrameError> MockRenderBackend::TakeInjectedSubmitRejected() noexcept
    {
        std::lock_guard lock(injectMutex);
        auto            out = std::move(injectedSubmitRejected);
        injectedSubmitRejected.reset();
        return out;
    }

    // ---- Test Control & Inspection ----

    void MockRenderBackend::SetDeferCompletion(bool defer) noexcept
    {
        autoCompleteFrames.store(!defer, std::memory_order_release);
    }

    void MockRenderBackend::SetAutoCompleteUploads(bool enabled) noexcept
    {
        autoCompleteUploadsFlag.store(enabled, std::memory_order_release);
    }

    void MockRenderBackend::SetCapabilities(BackendCapabilities caps) noexcept
    {
        config.capabilities = caps;
        ApplyCapabilityOverrides();
        bindless.Reset(config.capabilities.maxBindlessResources, config.capabilities.maxBindlessSamplers);
    }

    void MockRenderBackend::SetUploadQueuePolicy(UploadQueuePolicy policy) noexcept
    {
        if (IsValidUploadQueuePolicy(policy)) {
            uploadQueuePolicy.store(static_cast<uint8_t>(policy), std::memory_order_release);
        }
    }

    void MockRenderBackend::CompleteTimeline(TimelineId timeline, uint64_t value) noexcept
    {
        if (timeline == uploadTimelineId) {
            CompleteUploadUpTo(value);
            return;
        }
        std::function<void(uint64_t)> fn;
        {
            std::lock_guard lock(contextsMutex);
            for (const auto &e : registeredContexts) {
                if (e.timelineId == timeline) {
                    fn = e.onCompleteUpTo;
                    break;
                }
            }
        }
        if (fn) {
            fn(value);
        }
    }

    void MockRenderBackend::CompleteUploadUpTo(uint64_t value) noexcept
    {
        const uint64_t clamped = std::min(value, timelines.GetAllocated(uploadTimelineId));
        if (timelines.AdvanceCompleted(uploadTimelineId, clamped)) {
            InvokeUploadNotify();
        }
    }

    void MockRenderBackend::FailUpload(uint64_t value) noexcept
    {
        if (value == 0u || value > timelines.GetAllocated(uploadTimelineId)) {
            return;
        }
        {
            std::lock_guard lock(uploadStatusMutex);
            failedUploadValues.insert(value);
        }
        (void)timelines.AdvanceCompleted(uploadTimelineId, value);
        InvokeUploadNotify();
    }

    void MockRenderBackend::CompleteNext(TimelineId timeline) noexcept
    {
        if (timeline != INVALID_TIMELINE_ID) {
            const uint64_t nextVal = timelines.GetCompleted(timeline) + 1u;
            CompleteTimeline(timeline, nextVal);
            return;
        }
        const uint64_t nextUpload = timelines.GetCompleted(uploadTimelineId) + 1u;
        CompleteUploadUpTo(nextUpload);

        std::vector<std::pair<TimelineId, std::function<void(uint64_t)>>> ctxs;
        {
            std::lock_guard lock(contextsMutex);
            for (const auto &e : registeredContexts) {
                ctxs.emplace_back(e.timelineId, e.onCompleteUpTo);
            }
        }
        for (const auto &[tid, fn] : ctxs) {
            if (fn) {
                fn(timelines.GetCompleted(tid) + 1u);
            }
        }
    }

    void MockRenderBackend::CompleteAll() noexcept
    {
        if (!deviceLost.load(std::memory_order_acquire)) {
            const uint64_t allocUpload = timelines.GetAllocated(uploadTimelineId);
            if (allocUpload > 0u) {
                CompleteUploadUpTo(allocUpload);
            }
            std::vector<ContextRegistryEntry> ctxs;
            {
                std::lock_guard lock(contextsMutex);
                ctxs = registeredContexts;
            }
            for (const auto &e : ctxs) {
                if (e.onCompleteUpTo && e.getLastSubmitted) {
                    const uint64_t lastSub = e.getLastSubmitted();
                    if (lastSub > 0u) {
                        e.onCompleteUpTo(lastSub);
                    }
                }
            }
        }
    }

    void MockRenderBackend::CompleteUpTo(uint64_t serial) noexcept
    {
        CompleteUploadUpTo(serial);
        std::vector<std::function<void(uint64_t)>> ctxFns;
        {
            std::lock_guard lock(contextsMutex);
            for (const auto &e : registeredContexts) {
                ctxFns.push_back(e.onCompleteUpTo);
            }
        }
        for (const auto &fn : ctxFns) {
            if (fn) {
                fn(serial);
            }
        }
    }

    void MockRenderBackend::InjectDeviceLost(std::string reason)
    {
        {
            std::lock_guard lock(deviceLostReasonMutex);
            deviceLostReason = std::move(reason);
        }
        deviceLost.store(true, std::memory_order_release);

        // Fail all pending uploads and advance uploadTimeline so waiters unblock without stalling.
        {
            std::lock_guard slock(uploadSubmitMutex);
            const uint64_t  completedUpload = timelines.GetCompleted(uploadTimelineId);
            const uint64_t  allocatedUpload = timelines.GetAllocated(uploadTimelineId);
            if (allocatedUpload > completedUpload) {
                {
                    std::lock_guard ustat(uploadStatusMutex);
                    for (uint64_t v = completedUpload + 1u; v <= allocatedUpload; ++v) {
                        failedUploadValues.insert(v);
                    }
                }
                (void)timelines.AdvanceCompleted(uploadTimelineId, allocatedUpload);
            }
        }

        std::vector<std::function<void()>> ctxLost;
        {
            std::lock_guard lock(contextsMutex);
            for (const auto &e : registeredContexts) {
                ctxLost.push_back(e.onDeviceLost);
            }
        }
        for (const auto &fn : ctxLost) {
            if (fn) {
                fn();
            }
        }
        InvokeUploadNotify();
    }

    void MockRenderBackend::InjectNextUploadFailure(FrameError error)
    {
        std::lock_guard lock(injectMutex);
        injectedUploadFailure = std::move(error);
    }

    void MockRenderBackend::InjectNextUploadExecutionFailure()
    {
        std::lock_guard lock(injectMutex);
        injectedUploadExecutionFailure = true;
    }

    void MockRenderBackend::InjectNextFrameSubmitRejected(FrameError error)
    {
        std::lock_guard lock(injectMutex);
        injectedSubmitRejected = std::move(error);
    }

    void MockRenderBackend::InjectNextCompileFailure(FrameError error)
    {
        std::lock_guard lock(injectMutex);
        injectedCompileFailure = std::move(error);
    }

    void MockRenderBackend::InjectNextEncodeFailure(FrameError error)
    {
        std::lock_guard lock(injectMutex);
        injectedEncodeFailure = std::move(error);
    }

    bool MockRenderBackend::IsDeviceLost() const noexcept
    {
        return deviceLost.load(std::memory_order_acquire);
    }

    uint64_t MockRenderBackend::GetLastSubmittedSerial() const noexcept
    {
        std::lock_guard lock(mutex);
        return submittedSerial;
    }

    uint32_t MockRenderBackend::GetActiveFrameContextCount() const noexcept
    {
        return activeFrameContexts.load(std::memory_order_acquire);
    }

    MockLiveResourceCounts MockRenderBackend::GetLiveResourceCounts() const noexcept
    {
        uint32_t userBuffers = 0u;
        buffers.ForEachAlive([&](BufferHandle, const MockBuffer &b) {
            if (!b.internalUploadPage) {
                ++userBuffers;
            }
        });
        uint32_t userImages = 0u;
        images.ForEachAlive([&](ImageHandle, const MockImage &img) {
            if (!img.surfaceOwned) {
                ++userImages;
            }
        });
        return {userBuffers, userImages, samplers.AliveCount(), shaders.AliveCount(), surfaces.AliveCount(), bindless.LiveTotalCount()};
    }

    MockLiveResourceCounts MockRenderBackend::GetLiveHandleCounts() const noexcept
    {
        return GetLiveResourceCounts();
    }

    std::vector<MockSubmittedFrame> MockRenderBackend::GetSubmittedFrames() const
    {
        std::lock_guard lock(mutex);
        return submittedFrames;
    }

    std::vector<MockUploadRecord> MockRenderBackend::GetUploadRecords() const
    {
        std::lock_guard lock(uploadStatusMutex);
        return uploadRecords;
    }

    uint64_t MockRenderBackend::GetTotalUploadPayloadBytes() const noexcept
    {
        return totalUploadPayloadBytes.load(std::memory_order_acquire);
    }

    uint64_t MockRenderBackend::GetTotalUploadCopyBytes() const noexcept
    {
        return totalUploadCopyBytes.load(std::memory_order_acquire);
    }

    BindingGroupCache<MockBindingGroupBlock>::Stats MockRenderBackend::GetBindingGroupCacheStats() const noexcept
    {
        return bindingGroupCache.GetStats();
    }

    BindingGroupCache<MockBindingGroupBlock, SamplerTableCacheKey, SamplerTableCacheKeyHash>::Stats
    MockRenderBackend::GetSamplerTableCacheStats() const noexcept
    {
        return samplerTableCache.GetStats();
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockBuffer(BufferHandle handle) const noexcept
    {
        const auto buf = buffers.Lookup(handle);
        if (!buf) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale buffer handle"};
        }
        std::lock_guard wlock(buf->writeMutex);
        return buf->storage ? *buf->storage : std::vector<uint8_t>{};
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockImage(ImageHandle handle) const noexcept
    {
        const auto img = images.Lookup(handle);
        if (!img) {
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale image handle"};
        }
        std::lock_guard wlock(img->writeMutex);
        return img->storage;
    }

} // namespace sky::aurora
