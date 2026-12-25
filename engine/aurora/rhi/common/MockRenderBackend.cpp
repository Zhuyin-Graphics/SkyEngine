#include <common/MockRenderBackend.h>

#include <algorithm>
#include <array>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/BackendValidationUtils.h>
#include <core/async/ThreadPool.h>
#include <cstring>
#include <map>
#include <set>
#include <thread>
#include <tuple>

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

        bool ComputeImageSubresourceLayout(const BackendImageDesc &desc,
                                           uint32_t                mip,
                                           uint32_t                layer,
                                           MockImageSubresourceLayout &out) noexcept
        {
            const auto    &fmt = GetImageFormatInfo(desc.format);
            const uint32_t bw  = std::max(1u, fmt.blockWidth);
            const uint32_t bh  = std::max(1u, fmt.blockHeight);
            if (!fmt.blockSize || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers ||
                mip >= desc.mipLevels || layer >= desc.arrayLayers)
                return false;
            uint64_t offset = 0;
            for (uint32_t m = 0; m <= mip; ++m) {
                const uint32_t w          = std::max(1u, desc.extent.width >> m);
                const uint32_t h          = std::max(1u, desc.extent.height >> m);
                const uint32_t d          = std::max(1u, desc.extent.depth >> m);
                const uint64_t bx         = (uint64_t(w) + bw - 1) / bw;
                const uint64_t by         = (uint64_t(h) + bh - 1) / bh;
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
            if (!fmt.blockSize || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers)
                return 0;
            uint64_t total = 0;
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
                const uint64_t w          = std::max(1u, desc.extent.width >> mip);
                const uint64_t h          = std::max(1u, desc.extent.height >> mip);
                const uint64_t d          = std::max(1u, desc.extent.depth >> mip);
                const uint64_t bx         = (w + bw - 1) / bw;
                const uint64_t by         = (h + bh - 1) / bh;
                const uint64_t layerBytes = bx * by * d * fmt.blockSize;
                total += layerBytes * desc.arrayLayers;
            }
            return total;
        }

        std::optional<FrameError> ExtractImageReadbackSlice(const BackendImageDesc     &desc,
                                                            const std::vector<uint8_t> &storage,
                                                            const ReadbackRequest      &req,
                                                            std::vector<uint8_t>       &outPayload)
        {
            const uint32_t mip    = req.subRange.baseLevel;
            const uint32_t layer  = req.subRange.baseLayer;
            const uint32_t levels = req.subRange.levels ? req.subRange.levels : 1u;
            const uint32_t layers = req.subRange.layers ? req.subRange.layers : 1u;
            if (levels != 1u || layers != 1u || mip >= desc.mipLevels || layer >= desc.arrayLayers)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback requires a single valid mip and array layer"};

            MockImageSubresourceLayout sub{};
            if (!ComputeImageSubresourceLayout(desc, mip, layer, sub))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid image readback subresource layout"};

            Extent3D ext = req.extent;
            if (!ext.width && !ext.height && !ext.depth)
                ext = {sub.width, sub.height, sub.depth};
            if (!ext.width || !ext.height || !ext.depth || ext.width > sub.width || ext.height > sub.height || ext.depth > sub.depth)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image readback extent exceeds mip bounds"};

            const uint64_t bx         = (uint64_t(ext.width) + sub.blockWidth - 1) / sub.blockWidth;
            const uint64_t by         = (uint64_t(ext.height) + sub.blockHeight - 1) / sub.blockHeight;
            const uint64_t tightRow   = bx * sub.blockSize;
            const uint64_t totalBytes = tightRow * by * ext.depth;
            const size_t   outBytes   = static_cast<size_t>(std::min<uint64_t>(totalBytes, 16ull * 1024ull * 1024ull));
            outPayload.assign(outBytes, 0u);
            for (uint32_t z = 0; z < ext.depth; ++z) {
                for (uint64_t row = 0; row < by; ++row) {
                    const uint64_t dstOff = (uint64_t(z) * by + row) * tightRow;
                    const uint64_t srcOff = sub.offset + (uint64_t(z) * sub.rowCount + row) * sub.rowBytes;
                    if (dstOff >= outPayload.size() || srcOff >= storage.size())
                        continue;
                    const size_t copyLen = static_cast<size_t>(std::min<uint64_t>({tightRow, outPayload.size() - dstOff, storage.size() - srcOff}));
                    std::memcpy(outPayload.data() + dstOff, storage.data() + srcOff, copyLen);
                }
            }
            return std::nullopt;
        }

        void NormalizeMockReflection(ShaderReflection &r, std::span<const ShaderStageArtifactPtr> stages)
        {
            if (r.protocolVersion == 0u)
                r.protocolVersion = ShaderReflection::kProtocolVersion;
            if (r.kind == ShaderReflectionKind::DECLARATION)
                r.kind = ShaderReflectionKind::PROGRAM;
            r.complete = true;
            if (!r.stages) {
                for (const auto &stage : stages)
                    if (stage)
                        r.stages |= stage->identity.stage;
                for (const auto &res : r.resources)
                    r.stages |= res.stages;
                for (const auto &decl : r.declarations)
                    r.stages |= decl.stages;
                for (const auto &pc : r.pushConstants)
                    r.stages |= pc.stageFlags;
                if (!r.stages)
                    r.stages = stages.size() == 1 ? ShaderStageFlags(ShaderStageFlagBit::CS)
                                                  : ShaderStageFlags(ShaderStageFlagBit::VS | ShaderStageFlagBit::FS);
            }
            for (auto &res : r.resources) {
                if (!res.stages)
                    res.stages = r.stages;
                else
                    r.stages |= res.stages;
            }
            for (const auto &pc : r.pushConstants)
                r.stages |= pc.stageFlags;
            if (r.declarations.empty() && !r.resources.empty()) {
                for (auto &res : r.resources) {
                    if (res.declarationOwner.empty())
                        res.declarationOwner = "mock";
                }
                r.declarations = r.resources;
            } else {
                for (auto &res : r.resources) {
                    auto decl = std::find_if(r.declarations.begin(), r.declarations.end(),
                                             [&](const auto &d) { return d.set == res.set && d.binding == res.binding; });
                    if (res.declarationOwner.empty()) {
                        res.declarationOwner = (decl != r.declarations.end() && !decl->declarationOwner.empty()) ? decl->declarationOwner : "mock";
                    }
                    if (decl != r.declarations.end() && decl->declarationOwner.empty())
                        decl->declarationOwner = res.declarationOwner;
                }
                for (auto &decl : r.declarations) {
                    if (decl.declarationOwner.empty())
                        decl.declarationOwner = "mock";
                }
            }
            if (r.declaredBlocks.empty() && !r.blocks.empty()) {
                r.declaredBlocks = r.blocks;
            } else if (r.blocks.empty() && !r.declaredBlocks.empty()) {
                for (const auto &block : r.declaredBlocks) {
                    const bool active = std::any_of(r.resources.begin(), r.resources.end(), [&](const auto &res) {
                        return res.set == block.set && res.binding == block.binding;
                    });
                    if (active)
                        r.blocks.push_back(block);
                }
            }
            if (r.bindingModel == ShaderBindingModel::UNKNOWN)
                r.bindingModel = ShaderBindingModel::VULKAN_DESCRIPTORS;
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
                        if (!res.stages.TestBit(st))
                            continue;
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

        FrameGraphTelemetry BuildMockTelemetry(const FrozenFrameGraph    &graph,
                                               const FrameGraphAnalysis  &analysis,
                                               TransientAliasingMode      aliasingMode,
                                               uint32_t                   encodeWorkers) noexcept
        {
            FrameGraphTelemetry out{};
            const auto         &passes = graph.GetData().passes;
            out.totalPasses            = static_cast<uint32_t>(passes.size());
            out.livePasses             = static_cast<uint32_t>(analysis.livePasses.size());
            out.culledPasses           = out.totalPasses >= out.livePasses ? out.totalPasses - out.livePasses : 0u;
            out.aliasingMode           = aliasingMode;
            out.encodeWorkers          = std::max(1u, encodeWorkers);
            for (const uint32_t idx : analysis.livePasses) {
                if (idx >= passes.size())
                    continue;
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
                } else if (std::holds_alternative<FrameCustomPass>(pass)) {
                    ++out.customPasses;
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
    } // namespace

    struct MockRenderBackend::MockEncodeJob {
        EncodingTicket                           ticket;
        std::unique_ptr<MockCompiledFrame>       compiled;
        std::unique_ptr<MockRecordedFrame>       result;
        std::function<void()>                    onComplete;
        std::atomic_uint32_t                     remainingWorkers{0};
        std::atomic_bool                         cancelled{false};
        std::atomic_bool                         done{true};
        uint32_t                                 workerCount = 1;
        TransientAliasingMode                    aliasing    = TransientAliasingMode::HEAP;
    };

    class MockRenderBackend::MockUploadAllocator final : public IUploadPageAllocator {
    public:
        explicit MockUploadAllocator(MockRenderBackend &owner) noexcept : backend(owner)
        {
        }

        std::variant<FrameError, UploadPage> AllocatePage(uint64_t minBytes) noexcept override
        {
            if (!minBytes)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload page size must be nonzero"};
            auto bytes = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(minBytes), 0u);
            MockBuffer buf{};
            buf.desc.size          = minBytes;
            buf.desc.usage         = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE |
                                     BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX;
            buf.desc.memory        = MemoryType::CPU_TO_GPU;
            buf.storage            = bytes;
            buf.internalUploadPage = true;

            const uint64_t     pageId = nextPageId++;
            const BufferHandle handle = backend.buffers.Allocate(backend.deviceEpoch, std::move(buf));
            pageHandles[pageId]       = handle;
            pageBacking[pageId]       = bytes;
            return UploadPage{{}, bytes->data(), minBytes, pageId};
        }

        void ReleasePage(UploadPage &page) noexcept override
        {
            if (const auto it = pageHandles.find(page.pageId); it != pageHandles.end()) {
                backend.buffers.Destroy(it->second, backend.deviceEpoch);
                pageHandles.erase(it);
            }
            pageBacking.erase(page.pageId);
            page.mapped   = nullptr;
            page.capacity = 0;
        }

        BufferHandle FindHandle(uint64_t pageId) const noexcept
        {
            const auto it = pageHandles.find(pageId);
            return it == pageHandles.end() ? BufferHandle{} : it->second;
        }

    private:
        MockRenderBackend                                                  &backend;
        uint64_t                                                            nextPageId = 1;
        std::unordered_map<uint64_t, BufferHandle>                          pageHandles;
        std::unordered_map<uint64_t, std::shared_ptr<std::vector<uint8_t>>> pageBacking;
    };

    MockRenderBackend::MockRenderBackend(MockRenderBackendConfig cfg)
        : config(std::move(cfg))
        , aliasingMode(IsValidTransientAliasingMode(config.transientAliasingMode) ? config.transientAliasingMode : TransientAliasingMode::HEAP)
        , bindless(config.capabilities.maxBindlessResources, config.capabilities.maxBindlessSamplers)
    {
        if (config.inflightFrames == 0)
            config.inflightFrames = 1;
        deviceEpoch = NextBackendDeviceEpoch();
        std::lock_guard lock(mutex);
        InitSlotsLocked();
    }

    MockRenderBackend::~MockRenderBackend()
    {
        DrainAllAsyncJobs();
        std::lock_guard lock(mutex);
        for (auto &slot : slots) {
            if (slot.uploadArena)
                slot.uploadArena->Reset();
            slot.uploadArena.reset();
            slot.uploadAllocator.reset();
        }
        slots.clear();
    }

    void MockRenderBackend::InitSlotsLocked()
    {
        slots.clear();
        slots.resize(config.inflightFrames);
        FrameUploadArenaConfig arenaCfg{};
        arenaCfg.defaultPageBytes = std::max<uint64_t>(config.uploadPageBytes, 4096u);
        arenaCfg.maxTotalBytes    = std::max<uint64_t>(config.maxUploadBytes, arenaCfg.defaultPageBytes);
        for (auto &slot : slots) {
            slot.uploadAllocator = std::make_unique<MockUploadAllocator>(*this);
            slot.uploadArena     = std::make_unique<FrameUploadArena>(*slot.uploadAllocator, arenaCfg);
        }
    }

    void MockRenderBackend::DrainAllAsyncJobs() noexcept
    {
        std::vector<std::shared_ptr<MockEncodeJob>> active;
        {
            std::lock_guard lock(mutex);
            for (auto &slot : slots) {
                if (slot.asyncJob) {
                    slot.asyncJob->cancelled.store(true, std::memory_order_release);
                    active.push_back(slot.asyncJob);
                }
            }
        }
        for (const auto &job : active) {
            while (!job->done.load(std::memory_order_acquire))
                std::this_thread::yield();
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

    uint32_t MockRenderBackend::GetDeviceEpoch() const noexcept
    {
        std::lock_guard lock(mutex);
        return deviceEpoch;
    }

    PixelFormatFeatureFlags MockRenderBackend::GetFormatFeatureFlags(PixelFormat format) const noexcept
    {
        if (format == PixelFormat::UNDEFINED || format >= PixelFormat::MAX)
            return {};
        if (format == PixelFormat::D32)
            return PixelFormatFeatureFlagBit::DEPTH_STENCIL | PixelFormatFeatureFlagBit::SAMPLE;
        return PixelFormatFeatureFlagBit::COLOR | PixelFormatFeatureFlagBit::BLEND | PixelFormatFeatureFlagBit::SAMPLE |
               PixelFormatFeatureFlagBit::SAMPLE_FILTER | PixelFormatFeatureFlagBit::STORAGE;
    }

    FrameError MockRenderBackend::MakeDeviceLostError() const
    {
        return FrameError{FrameErrorCode::DEVICE_LOST, deviceLostReason.empty() ? "Mock device lost" : deviceLostReason};
    }

    std::optional<FrameError> MockRenderBackend::ValidateSlotLocked(BackendFrameSlot slot, bool allowTerminal) const noexcept
    {
        if (!allowTerminal && deviceLost)
            return MakeDeviceLostError();
        if (!slot.IsValid() || slot.epoch != deviceEpoch)
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Frame slot belongs to a different device epoch"};
        if (slot.slot >= slots.size() || slots[slot.slot].generation != slot.generation)
            return FrameError{FrameErrorCode::STALE_LEASE, "Frame slot generation is stale"};
        if (slots[slot.slot].phase != SlotPhase::RECORDING)
            return FrameError{FrameErrorCode::INVALID_STATE, "Frame slot is not in recording state"};
        return std::nullopt;
    }

    std::variant<FrameError, BufferHandle> MockRenderBackend::CreateBuffer(const BackendBufferDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!desc.size || !desc.usage || !IsValidMemoryType(desc.memory))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock buffer descriptor"};
        MockBuffer buf;
        buf.desc           = desc;
        buf.desc.debugName = nullptr;
        buf.storage        = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(std::min<uint64_t>(desc.size, 16ull * 1024 * 1024)), 0u);
        return buffers.Allocate(deviceEpoch, std::move(buf));
    }

    FrameOperationResult MockRenderBackend::DestroyBuffer(BufferHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = buffers.Find(handle, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        if (rec->internalUploadPage)
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot destroy backend-owned frame upload buffer"};
        if (const auto it = trackedBuffers.find(handle); it != trackedBuffers.end()) {
            if (it->second.pending == 0 && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial)
                trackedBuffers.erase(it);
            else
                it->second.destroyed = true;
        }
        buffers.Destroy(handle, deviceEpoch);
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::WriteHostBuffer(BufferHandle handle, uint64_t offset, std::span<const std::byte> data) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        auto *rec = buffers.Find(handle, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        if (rec->desc.memory == MemoryType::GPU_ONLY)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer requires host-visible memory"};
        if (offset > rec->desc.size || data.size() > rec->desc.size - offset)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "WriteHostBuffer range exceeds buffer bounds"};
        if (!data.empty() && rec->storage && offset < rec->storage->size()) {
            const size_t copyBytes = static_cast<size_t>(std::min<uint64_t>(data.size(), rec->storage->size() - offset));
            std::memcpy(rec->storage->data() + offset, data.data(), copyBytes);
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageHandle> MockRenderBackend::CreateImage(const BackendImageDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !IsValidSampleCount(desc.samples) || !desc.extent.width || !desc.extent.height ||
            !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers || !desc.usage)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock image descriptor"};
        const uint64_t bytes = ComputeImageStorageBytes(desc);
        if (!bytes)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mock image has zero footprint"};
        MockImage img;
        img.desc           = desc;
        img.desc.debugName = nullptr;
        img.storage.assign(static_cast<size_t>(std::min<uint64_t>(bytes, 16ull * 1024 * 1024)), 0u);
        return images.Allocate(deviceEpoch, std::move(img));
    }

    FrameOperationResult MockRenderBackend::DestroyImage(ImageHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = images.Find(handle, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        if (rec->surfaceOwned)
            return FrameError{FrameErrorCode::INVALID_STATE, "Surface-owned image must be retired via SubmitFrame or AbandonSurface"};
        if (const auto it = trackedImages.find(handle); it != trackedImages.end()) {
            if (it->second.pending == 0 && it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial) {
                trackedImageSubresources -= it->second.subresourceCount;
                trackedImages.erase(it);
            } else {
                it->second.destroyed = true;
            }
        }
        images.Destroy(handle, deviceEpoch);
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SamplerHandle> MockRenderBackend::CreateSampler(const BackendSamplerDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!IsValidSamplerDesc(desc))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock sampler descriptor"};
        return samplers.Allocate(deviceEpoch, MockSampler{desc});
    }

    FrameOperationResult MockRenderBackend::DestroySampler(SamplerHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!samplers.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch sampler handle"};
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ShaderHandle> MockRenderBackend::CreateShader(const BackendShaderDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (desc.stages.empty() || desc.stages.size() > 2)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader requires 1 or 2 stage artifacts"};

        ShaderReflection merged;
        std::string      error;
        uint64_t         generation  = 0;
        const bool       hasExplicit = HasExplicitReflection(desc.reflection);
        for (const auto &stage : desc.stages) {
            if (!stage)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader stage artifact is null"};
            generation ^= stage->artifactId + 0x9e3779b97f4a7c15ull + (generation << 6) + (generation >> 2);
            if (!hasExplicit && HasExplicitReflection(stage->reflection)) {
                ShaderReflection stageRefl = stage->reflection;
                NormalizeMockReflection(stageRefl, std::span<const ShaderStageArtifactPtr>(&stage, 1));
                if (!MergeShaderReflections(stageRefl, merged, error))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
            }
        }
        if (hasExplicit) {
            merged = desc.reflection;
            NormalizeMockReflection(merged, desc.stages);
        }

        // Validate optional specialization constants.
        if (desc.specialization) {
            std::set<std::pair<ShaderStageFlagBit, uint32_t>> seenSpecs;
            for (const auto &entry : desc.specialization->entries) {
                if (entry.type >= ShaderVariantType::END || !seenSpecs.emplace(entry.stage, entry.id).second ||
                    (entry.type == ShaderVariantType::BOOL && entry.value > 1))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate shader specialization entry"};
                bool stageHasBindings = false;
                bool matched          = false;
                for (const auto &stage : desc.stages) {
                    if (stage->identity.stage != entry.stage)
                        continue;
                    if (!stage->variantBindings.empty())
                        stageHasBindings = true;
                    for (const auto &vb : stage->variantBindings) {
                        if (vb.lowering == ShaderVariantLowering::NATIVE && vb.nativeId == entry.id && vb.type == entry.type && vb.key == entry.key)
                            matched = true;
                    }
                }
                if (stageHasBindings && !matched)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Specialization entry does not match stage variant declaration"};
                generation ^= (uint64_t(entry.id) << 32) ^ uint64_t(entry.value) ^ (uint64_t(entry.stage) << 16);
            }
        }

        // Validate and apply dynamic binding policies (accepting pre- or post-policy explicit reflection).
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
            if (!seenPolicies.emplace(policy.set, policy.binding).second || (!validUniform && !validStorage))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate dynamic binding policy"};
            found->type = policy.type;
            auto foundDecl = std::find_if(merged.declarations.begin(), merged.declarations.end(),
                                          [&](const auto &r) { return r.set == policy.set && r.binding == policy.binding; });
            if (foundDecl != merged.declarations.end())
                foundDecl->type = policy.type;
        }

        ShaderParameterTable table;
        generation ^= ShaderReflectionFingerprint(merged);
        if (HasExplicitReflection(merged)) {
            if (!ValidateShaderReflection(merged, error))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
            if (!BuildShaderParameterTable(merged, generation ? generation : 1u, desc.parameterAliases, table, error))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error};
        } else {
            table.generation = generation ? generation : 1u;
            table.aliases    = desc.parameterAliases;
        }

        MockShader shader{};
        shader.reflection = std::make_shared<const ShaderReflection>(std::move(merged));
        shader.parameters = std::make_shared<const ShaderParameterTable>(std::move(table));
        return shaders.Allocate(deviceEpoch, std::move(shader));
    }

    FrameOperationResult MockRenderBackend::DestroyShader(ShaderHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!shaders.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch shader handle"};
        return FrameOperationComplete{};
    }

    std::optional<BackendBufferDesc> MockRenderBackend::GetBufferDesc(BufferHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = buffers.Find(handle, deviceEpoch);
        return rec ? std::optional<BackendBufferDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendImageDesc> MockRenderBackend::GetImageDesc(ImageHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = images.Find(handle, deviceEpoch);
        return rec ? std::optional<BackendImageDesc>(rec->desc) : std::nullopt;
    }

    std::optional<BackendSamplerDesc> MockRenderBackend::GetSamplerDesc(SamplerHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = samplers.Find(handle, deviceEpoch);
        return rec ? std::optional<BackendSamplerDesc>(rec->desc) : std::nullopt;
    }

    std::shared_ptr<const ShaderReflection> MockRenderBackend::GetShaderReflection(ShaderHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = shaders.Find(handle, deviceEpoch);
        return rec ? rec->reflection : nullptr;
    }

    std::shared_ptr<const ShaderParameterTable> MockRenderBackend::GetShaderParameterTable(ShaderHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *rec = shaders.Find(handle, deviceEpoch);
        return rec ? rec->parameters : nullptr;
    }

    std::variant<FrameError, SurfaceHandle> MockRenderBackend::CreateSurface(const BackendSurfaceDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!desc.width || !desc.height || !desc.imageCount || desc.preferredFormat == PixelFormat::UNDEFINED ||
            desc.preferredFormat >= PixelFormat::MAX)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock surface descriptor"};
        return surfaces.Allocate(deviceEpoch, MockSurface{desc, 1, 1, {}});
    }

    SurfaceQueryResult MockRenderBackend::QuerySurface(SurfaceHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        const auto *surf = surfaces.Find(handle, deviceEpoch);
        if (!surf)
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        return {{PresentationStatus::READY, {}},
                {{surf->desc.width, surf->desc.height}, surf->desc.preferredFormat, SurfaceTransform::IDENTITY, surf->revision}};
    }

    SurfaceAcquireResult MockRenderBackend::AcquireSurface(SurfaceHandle handle, uint64_t /*timeoutNs*/) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return {{PresentationStatus::SURFACE_LOST, {GpuErrorCode::DEVICE_LOST}}, {}};
        auto *surf = surfaces.Find(handle, deviceEpoch);
        if (!surf)
            return {{PresentationStatus::FAILED, {GpuErrorCode::INVALID_ARGUMENT}}, {}};
        if (surf->activeAcquires.size() >= surf->desc.imageCount)
            return {{PresentationStatus::BUSY, {}}, {}};

        const uint64_t acqSerial = surf->nextAcquireSerial++;
        MockImage      img{};
        img.desc.imageType       = ImageType::IMAGE_2D;
        img.desc.format          = surf->desc.preferredFormat;
        img.desc.extent          = {surf->desc.width, surf->desc.height, 1};
        img.desc.mipLevels       = 1;
        img.desc.arrayLayers     = 1;
        img.desc.samples         = SampleCount::X1;
        img.desc.usage           = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_DST;
        img.desc.memory          = MemoryType::GPU_ONLY;
        img.surfaceOwned         = true;
        img.surfaceHandle        = handle;
        img.surfaceAcquireSerial = acqSerial;
        const uint64_t bytes     = ComputeImageStorageBytes(img.desc);
        img.storage.assign(static_cast<size_t>(std::min<uint64_t>(bytes, 4ull * 1024 * 1024)), 0u);

        Image::Descriptor rhiDesc{};
        rhiDesc.imageType   = img.desc.imageType;
        rhiDesc.format      = img.desc.format;
        rhiDesc.extent      = img.desc.extent;
        rhiDesc.mipLevels   = img.desc.mipLevels;
        rhiDesc.arrayLayers = img.desc.arrayLayers;
        rhiDesc.samples     = img.desc.samples;
        rhiDesc.usage       = img.desc.usage;
        rhiDesc.memory      = img.desc.memory;

        const ImageHandle imgHandle = images.Allocate(deviceEpoch, std::move(img));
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
        std::lock_guard lock(mutex);
        auto           *surf = surfaces.Find(handle, deviceEpoch);
        if (!surf)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle"};
        auto it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(),
                               [&](const MockSurfaceAcquire &a) { return a.acquireSerial == acquireSerial; });
        if (it == surf->activeAcquires.end())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Unknown surface acquire serial"};
        if (it->submitted)
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot abandon already-submitted surface acquire"};
        images.Destroy(it->imageHandle, deviceEpoch);
        surf->activeAcquires.erase(it);
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!width || !height)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Surface dimensions must be nonzero"};
        auto *surf = surfaces.Find(handle, deviceEpoch);
        if (!surf)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle"};
        if (!surf->activeAcquires.empty())
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot resize surface with active acquired images"};
        surf->desc.width  = width;
        surf->desc.height = height;
        ++surf->revision;
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::DestroySurface(SurfaceHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        auto            removed = surfaces.Take(handle, deviceEpoch);
        if (!removed)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle"};
        for (const auto &acq : removed->activeAcquires)
            images.Destroy(acq.imageHandle, deviceEpoch);
        return FrameOperationComplete{};
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        const auto *rec = images.Find(image, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        if (rec->surfaceOwned)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Surface-owned image cannot be registered in bindless table"};
        const ImageUsageFlagBit requiredUsage =
            kind == BindlessResourceKind::STORAGE_IMAGE ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED;
        if (!rec->desc.usage.TestBit(requiredUsage))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image lacks required SAMPLED or STORAGE usage"};
        return bindless.Allocate(kind, (static_cast<uint64_t>(image.generation) << 32) | image.index);
    }

    std::variant<FrameError, BindlessHandle>
    MockRenderBackend::RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        const auto *rec = buffers.Find(buffer, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        const BufferUsageFlagBit requiredUsage =
            kind == BindlessResourceKind::UNIFORM_BUFFER ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE;
        if (!rec->desc.usage.TestBit(requiredUsage))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer lacks required UNIFORM or STORAGE usage"};
        if (offset > rec->desc.size || (range != 0 && range > rec->desc.size - offset) || (range == 0 && offset == rec->desc.size))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer offset/range exceeds buffer bounds"};
        return bindless.Allocate(kind, (static_cast<uint64_t>(buffer.generation) << 32) | buffer.index);
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessSampler(SamplerHandle sampler) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!samplers.Find(sampler, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch sampler handle"};
        return bindless.Allocate(BindlessResourceKind::SAMPLER, (static_cast<uint64_t>(sampler.generation) << 32) | sampler.index);
    }

    FrameOperationResult MockRenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        return bindless.Free(handle);
    }

    FrameOperationResult MockRenderBackend::TrackBuffer(BufferHandle handle, CopyBufferState initial) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!IsValidFrameBufferState(initial))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid initial buffer state"};
        if (!buffers.Find(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        if (trackedBuffers.contains(handle))
            return FrameError{FrameErrorCode::INVALID_STATE, "Buffer handle is already tracked"};
        if (trackedBuffers.size() + trackedImages.size() >= config.trackedResources)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Tracked resource limit reached"};
        TrackedBufferEntry entry{};
        entry.snapshot.accepted  = initial;
        entry.snapshot.completed = initial;
        trackedBuffers.emplace(handle, entry);
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::TrackImage(ImageHandle handle, ImageBoundaryState initial) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        const auto *rec = images.Find(handle, deviceEpoch);
        if (!rec)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        const uint64_t subresources = uint64_t(rec->desc.mipLevels) * rec->desc.arrayLayers;
        if (auto err = ValidateImageBoundaryState(initial, subresources))
            return *err;
        if (trackedImages.contains(handle))
            return FrameError{FrameErrorCode::INVALID_STATE, "Image handle is already tracked"};
        if (trackedBuffers.size() + trackedImages.size() >= config.trackedResources ||
            subresources > config.trackedImageSubresources - trackedImageSubresources)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Tracked image budget exceeded"};
        ImageContentSnapshot contents;
        if (initial == ImageLayout::UNDEFINED)
            contents = std::make_shared<const std::vector<ImageContentSpan>>();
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

    std::variant<FrameError, TrackedBufferStateSnapshot> MockRenderBackend::GetBufferState(BufferHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        const auto it = trackedBuffers.find(handle);
        if (it == trackedBuffers.end() || it->second.destroyed)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked"};
        return it->second.snapshot;
    }

    std::variant<FrameError, TrackedImageStateSnapshot> MockRenderBackend::GetImageState(ImageHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        const auto it = trackedImages.find(handle);
        if (it == trackedImages.end() || it->second.destroyed)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked"};
        return it->second.snapshot;
    }

    FrameOperationResult MockRenderBackend::UntrackBuffer(BufferHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        const auto it = trackedBuffers.find(handle);
        if (it == trackedBuffers.end() || it->second.destroyed)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is not tracked"};
        if (it->second.pending > 0 || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial)
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot untrack buffer with in-flight work"};
        trackedBuffers.erase(it);
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::UntrackImage(ImageHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        const auto it = trackedImages.find(handle);
        if (it == trackedImages.end() || it->second.destroyed)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image handle is not tracked"};
        if (it->second.pending > 0 || it->second.snapshot.acceptedSerial != it->second.snapshot.completedSerial)
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot untrack image with in-flight work"};
        trackedImageSubresources -= it->second.subresourceCount;
        trackedImages.erase(it);
        return FrameOperationComplete{};
    }

    BeginBackendSlotResult MockRenderBackend::BeginFrameSlot() noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        for (uint32_t offset = 0; offset < slots.size(); ++offset) {
            const uint32_t idx = (slotCursor + offset) % static_cast<uint32_t>(slots.size());
            auto          &s   = slots[idx];
            if (s.phase != SlotPhase::IDLE || s.generation == UINT64_MAX)
                continue;
            s.uploadArena->BeginFrame(++uploadFrameSerial);
            ++s.generation;
            s.phase           = SlotPhase::RECORDING;
            s.issuedPlan      = nullptr;
            s.issuedIdentity  = {};
            s.issuedRecording = nullptr;
            s.ticket.reset();
            s.asyncJob.reset();
            s.encoded  = FramePending{};
            s.reported = false;
            slotCursor = (idx + 1) % static_cast<uint32_t>(slots.size());
            return BackendFrameSlot{idx, s.generation, deviceEpoch};
        }
        return FrameBusy{};
    }

    std::variant<FrameError, BackendUploadSlice>
    MockRenderBackend::AllocateFrameUpload(BackendFrameSlot slot, uint64_t size, uint64_t alignment) noexcept
    {
        std::lock_guard lock(mutex);
        if (auto err = ValidateSlotLocked(slot))
            return std::move(*err);
        auto &s = slots[slot.slot];
        if (s.ticket || !s.borrower.expired())
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot allocate upload while slot has active compiled/encoding work"};
        auto allocated = s.uploadArena->Allocate(size, alignment);
        if (auto *err = std::get_if<FrameError>(&allocated))
            return std::move(*err);
        const auto        &slice  = std::get<FrameUploadSlice>(allocated);
        const BufferHandle handle = s.uploadAllocator->FindHandle(slice.pageId);
        if (!handle.IsValid())
            return FrameError{FrameErrorCode::INVALID_STATE, "Mock upload page handle missing"};
        return BackendUploadSlice{handle, slice.cpuPtr, slice.offset, slice.size, slice.pageId};
    }

    FrameOperationResult MockRenderBackend::DiscardFrameSlot(BackendFrameSlot slot) noexcept
    {
        std::lock_guard lock(mutex);
        if (auto err = ValidateSlotLocked(slot, /*allowTerminal=*/true))
            return std::move(*err);
        auto &s = slots[slot.slot];
        if (s.ticket || !s.borrower.expired())
            return FrameError{FrameErrorCode::INVALID_STATE, "Cannot discard slot while plan or encoding is active"};
        s.issuedPlan      = nullptr;
        s.issuedIdentity  = {};
        s.issuedRecording = nullptr;
        s.phase           = SlotPhase::IDLE;
        return FrameOperationComplete{};
    }

    FrameCompileResult MockRenderBackend::CompileFrame(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph) noexcept
    {
        if (!graph)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "FrozenFrameGraph is null"};
        auto analyzed = AnalyzeFrameGraph(*graph);
        if (auto *err = std::get_if<FrameError>(&analyzed))
            return std::move(*err);
        auto analysis = std::move(std::get<FrameGraphAnalysis>(analyzed));

        std::lock_guard lock(mutex);
        if (auto err = ValidateSlotLocked(slot))
            return std::move(*err);
        auto &s = slots[slot.slot];
        if (s.ticket || !s.borrower.expired())
            return FrameError{FrameErrorCode::INVALID_STATE, "Slot already has active compiled or encoding work"};

        const auto &data = graph->GetData();
        // Validate every non-transient buffer/image/surface/shader/sampler handle against slot tables.
        for (const auto &b : data.buffers) {
            if (b.transient)
                continue;
            const auto *rec = buffers.Find(b.buffer, deviceEpoch);
            if (!rec)
                return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch buffer handle"};
            if (b.size != rec->desc.size || (b.usage.value & ~rec->desc.usage.value) != 0)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph buffer size or usage does not match backend buffer"};
        }
        for (const auto &img : data.images) {
            if (img.transient)
                continue;
            if (img.surface.IsValid()) {
                const auto *surf = surfaces.Find(img.surface, deviceEpoch);
                if (!surf)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid or stale surface handle"};
                const auto it = std::find_if(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                    return a.acquireSerial == img.surfaceAcquireSerial && !a.submitted;
                });
                if (it == surf->activeAcquires.end())
                    return FrameError{FrameErrorCode::STALE_LEASE, "Graph references inactive surface acquire serial"};
                if (img.image.IsValid() && img.image != it->imageHandle)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph image handle does not match surface acquire"};
            } else {
                const auto *rec = images.Find(img.image, deviceEpoch);
                if (!rec)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch image handle"};
                if (rec->surfaceOwned) {
                    const auto *surf = surfaces.Find(rec->surfaceHandle, deviceEpoch);
                    if (!surf || std::none_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                            return a.acquireSerial == rec->surfaceAcquireSerial && !a.submitted;
                        }))
                        return FrameError{FrameErrorCode::STALE_LEASE, "Surface-backed image acquire is no longer active"};
                }
                if (rec->desc.format != img.descriptor.format || rec->desc.extent.width != img.descriptor.extent.width ||
                    rec->desc.extent.height != img.descriptor.extent.height || rec->desc.extent.depth != img.descriptor.extent.depth ||
                    rec->desc.mipLevels != img.descriptor.mipLevels || rec->desc.arrayLayers != img.descriptor.arrayLayers ||
                    (img.descriptor.usage.value & ~rec->desc.usage.value) != 0)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Graph image descriptor does not match backend image"};
            }
        }
        auto checkShader = [&](ShaderHandle sh) -> std::optional<FrameError> {
            const auto *rec = shaders.Find(sh, deviceEpoch);
            if (!rec)
                return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch shader handle"};
            return std::nullopt;
        };
        auto checkGroups = [&](const FrameBindingGroups &groups) -> std::optional<FrameError> {
            for (const auto &use : groups) {
                if (!use.group)
                    continue;
                if (auto err = checkShader(use.group->GetData().layoutOwner))
                    return err;
                for (const auto &smp : use.group->GetData().samplers) {
                    if (!samplers.Find(smp.sampler, deviceEpoch))
                        return FrameError{FrameErrorCode::STALE_LEASE, "Graph references invalid, stale, or foreign-epoch sampler handle"};
                }
            }
            return std::nullopt;
        };
        for (const auto &pass : data.passes) {
            if (const auto *raster = std::get_if<FrameRasterPass>(&pass)) {
                for (const auto &draw : raster->draws) {
                    if (auto err = checkShader(draw.shader))
                        return std::move(*err);
                    if (auto err = checkGroups(draw.groups))
                        return std::move(*err);
                }
            } else if (const auto *compute = std::get_if<FrameComputePass>(&pass)) {
                if (auto err = checkShader(compute->shader))
                    return std::move(*err);
                if (auto err = checkGroups(compute->groups))
                    return std::move(*err);
            }
        }

        if (analysis.livePasses.empty())
            return FrameNoWork{};

        // Validate tracked resource boundary states.
        auto changes = std::make_shared<MockStateChanges>();
        for (const uint32_t bIdx : analysis.usedBuffers) {
            const auto &b = data.buffers[bIdx];
            if (b.transient)
                continue;
            const auto it = trackedBuffers.find(b.buffer);
            if (it == trackedBuffers.end())
                continue;
            if (it->second.snapshot.accepted != b.initial)
                return FrameError{FrameErrorCode::INVALID_STATE, "Buffer initial state differs from tracked accepted state"};
            changes->buffers.push_back({b.buffer, b.final});
        }
        for (const uint32_t iIdx : analysis.usedImages) {
            const auto &img = data.images[iIdx];
            if (img.transient)
                continue;
            const auto it = trackedImages.find(img.image);
            if (it == trackedImages.end())
                continue;
            if (it->second.snapshot.acceptedContents) {
                const auto requested = ResolveInitializedImageContents(img);
                if (const auto *err = std::get_if<FrameError>(&requested))
                    return *err;
                const auto &accepted = *it->second.snapshot.acceptedContents;
                for (const auto range : std::get<ResolvedImageContents>(requested).ranges) {
                    const auto containing = std::lower_bound(accepted.begin(), accepted.end(), range.begin,
                                                             [](const auto span, uint64_t start) { return span.end <= start; });
                    if (containing == accepted.end() || containing->begin > range.begin || containing->end < range.end)
                        return FrameError{FrameErrorCode::INVALID_STATE, "Image contents exceed accepted queue contents"};
                }
            }
            if (it->second.snapshot.accepted != img.initial)
                return FrameError{FrameErrorCode::INVALID_STATE, "Image initial state differs from tracked accepted state"};
            changes->images.push_back({img.image, img.final, analysis.finalImageContents[iIdx]});
        }

        auto compiled          = std::make_unique<MockCompiledFrame>();
        compiled->identity     = {slot, graph->GetId(), ++recordingId};
        compiled->graph        = std::move(graph);
        compiled->analysis     = std::move(analysis);
        compiled->borrower     = std::make_shared<const uint8_t>(0);
        compiled->stateChanges = std::move(changes);

        s.borrower        = compiled->borrower;
        s.issuedPlan      = compiled.get();
        s.issuedIdentity  = compiled->identity;
        s.issuedRecording = nullptr;
        return std::unique_ptr<BackendCompiledFrame>(std::move(compiled));
    }

    FrameDispatchResult MockRenderBackend::DispatchEncode(std::unique_ptr<BackendCompiledFrame> &compiled, ThreadPool *framePool) noexcept
    {
        if (!compiled)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compiled frame is null"};
        const auto id = compiled->GetIdentity();

        std::shared_ptr<MockEncodeJob> asyncJob;
        EncodingTicket                 ticket{};
        {
            std::lock_guard lock(mutex);
            if (auto err = ValidateSlotLocked(id.slot))
                return std::move(*err);
            auto &s = slots[id.slot.slot];
            if (compiled.get() != s.issuedPlan || id != s.issuedIdentity || s.ticket)
                return FrameError{FrameErrorCode::INVALID_STATE, "Compiled frame does not match active slot"};

            std::unique_ptr<MockCompiledFrame> plan(static_cast<MockCompiledFrame *>(compiled.release()));
            s.issuedPlan     = nullptr;
            s.issuedIdentity = {};
            ticket           = {id, ++sessionId};
            s.ticket         = ticket;

            if (framePool && framePool->GetThreadCount() > 0) {
                asyncJob               = std::make_shared<MockEncodeJob>();
                asyncJob->ticket       = ticket;
                asyncJob->compiled     = std::move(plan);
                asyncJob->onComplete   = wakeupCallback;
                asyncJob->workerCount  = std::min<uint32_t>(static_cast<uint32_t>(framePool->GetThreadCount()),
                                                            std::max<uint32_t>(1u, static_cast<uint32_t>(asyncJob->compiled->analysis.livePasses.size())));
                asyncJob->aliasing     = aliasingMode;
                asyncJob->remainingWorkers.store(asyncJob->workerCount, std::memory_order_relaxed);
                asyncJob->done.store(false, std::memory_order_release);
                s.asyncJob = asyncJob;
                s.encoded  = FramePending{};
            } else {
                auto rec          = std::make_unique<MockRecordedFrame>();
                rec->identity     = plan->identity;
                rec->hasReceipt   = true;
                rec->receipt      = {plan->graph, plan->analysis.livePasses};
                rec->borrower     = plan->borrower;
                rec->stateChanges = plan->stateChanges;
                rec->telemetry    = BuildMockTelemetry(*plan->graph, plan->analysis, aliasingMode, 1u);
                s.issuedRecording = rec.get();
                s.encoded         = std::unique_ptr<RecordedFrame>(std::move(rec));
            }
        }

        if (asyncJob) {
            SmallVector<ThreadTask, 16> tasks;
            for (uint32_t w = 0; w < asyncJob->workerCount; ++w) {
                tasks.push_back(ThreadTask([job = asyncJob](ThreadContext &) {
                    if (job->remainingWorkers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        if (!job->cancelled.load(std::memory_order_acquire)) {
                            auto rec          = std::make_unique<MockRecordedFrame>();
                            rec->identity     = job->compiled->identity;
                            rec->hasReceipt   = true;
                            rec->receipt      = {job->compiled->graph, job->compiled->analysis.livePasses};
                            rec->borrower     = job->compiled->borrower;
                            rec->stateChanges = job->compiled->stateChanges;
                            rec->telemetry    = BuildMockTelemetry(*job->compiled->graph, job->compiled->analysis, job->aliasing, job->workerCount);
                            job->result       = std::move(rec);
                        }
                        auto notify = std::move(job->onComplete);
                        if (notify)
                            notify();
                        job->done.store(true, std::memory_order_release);
                    }
                }));
            }
            framePool->ScheduleBatch({tasks.begin(), tasks.size()});
        }
        return ticket;
    }

    FrameCollectResult MockRenderBackend::TryCollectEncode(const EncodingTicket &ticket) noexcept
    {
        std::lock_guard lock(mutex);
        if (auto err = ValidateSlotLocked(ticket.frame.slot))
            return std::move(*err);
        auto &s = slots[ticket.frame.slot.slot];
        if (!s.ticket || *s.ticket != ticket)
            return FrameError{FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch"};
        if (s.asyncJob) {
            if (!s.asyncJob->done.load(std::memory_order_acquire))
                return FramePending{};
            auto finished = std::move(s.asyncJob);
            s.ticket.reset();
            if (finished->cancelled.load(std::memory_order_acquire))
                return EncodingCancelled{};
            s.issuedRecording = finished->result.get();
            return std::unique_ptr<RecordedFrame>(std::move(finished->result));
        }
        if (std::holds_alternative<FramePending>(s.encoded))
            return FramePending{};
        auto result = std::move(s.encoded);
        s.encoded   = FramePending{};
        s.ticket.reset();
        return result;
    }

    FrameOperationResult MockRenderBackend::CancelEncode(const EncodingTicket &ticket) noexcept
    {
        std::shared_ptr<MockEncodeJob> jobToDrain;
        {
            std::lock_guard lock(mutex);
            if (auto err = ValidateSlotLocked(ticket.frame.slot))
                return std::move(*err);
            auto &s = slots[ticket.frame.slot.slot];
            if (!s.ticket || *s.ticket != ticket)
                return FrameError{FrameErrorCode::INVALID_STATE, "Encoding ticket mismatch"};
            if (s.asyncJob) {
                s.asyncJob->cancelled.store(true, std::memory_order_release);
                jobToDrain = s.asyncJob;
            } else {
                s.issuedRecording = nullptr;
                s.encoded         = EncodingCancelled{};
            }
        }
        if (jobToDrain) {
            while (!jobToDrain->done.load(std::memory_order_acquire))
                std::this_thread::yield();
        }
        return FrameOperationComplete{};
    }

    FrameSubmitResult MockRenderBackend::SubmitFrame(std::unique_ptr<RecordedFrame>     &recorded,
                                                     std::span<const SurfacePresentItem> presents,
                                                     std::span<const ReadbackRequest>    readbacks) noexcept
    {
        if (!recorded)
            return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "RecordedFrame is null"}};

        std::function<void()> wakeup;
        SubmissionToken       token{};
        {
            std::lock_guard lock(mutex);
            if (deviceLost)
                return SubmissionRejected{MakeDeviceLostError()};
            const auto id = recorded->GetIdentity();
            if (auto err = ValidateSlotLocked(id.slot))
                return SubmissionRejected{std::move(*err)};
            auto &s = slots[id.slot.slot];
            if (recorded.get() != s.issuedRecording || s.borrower.expired())
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "RecordedFrame does not match active slot"}};
            auto *frame = static_cast<MockRecordedFrame *>(recorded.get());
            if (s.borrower.lock() != frame->borrower)
                return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "RecordedFrame borrower mismatch"}};

            // Validate surface presents.
            std::vector<std::pair<SurfaceHandle, uint64_t>> seenPresents;
            for (const auto &item : presents) {
                if (std::any_of(seenPresents.begin(), seenPresents.end(),
                                [&](const auto &p) { return p.first == item.surface && p.second == item.acquireSerial; }))
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate surface present item"}};
                seenPresents.emplace_back(item.surface, item.acquireSerial);
                const auto *surf = surfaces.Find(item.surface, deviceEpoch);
                if (!surf)
                    return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Invalid or stale surface handle in presents"}};
                const bool active = std::any_of(surf->activeAcquires.begin(), surf->activeAcquires.end(), [&](const MockSurfaceAcquire &a) {
                    return a.acquireSerial == item.acquireSerial && !a.submitted;
                });
                if (!active)
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_STATE, "Surface acquire serial is inactive or already submitted"}};
            }

            // Validate and execute any mock BufferCopyPass so readbacks reflect copy results.
            if (frame->hasReceipt && frame->receipt.graph) {
                const auto &gdata = frame->receipt.graph->GetData();
                for (const uint32_t pIdx : frame->receipt.passes) {
                    if (const auto *copy = std::get_if<BufferCopyPass>(&gdata.passes[pIdx])) {
                        const auto &srcB = gdata.buffers[copy->source.index];
                        const auto &dstB = gdata.buffers[copy->destination.index];
                        if (!srcB.transient && !dstB.transient) {
                            auto *sBuf = buffers.Find(srcB.buffer, deviceEpoch);
                            auto *dBuf = buffers.Find(dstB.buffer, deviceEpoch);
                            if (sBuf && dBuf && sBuf->storage && dBuf->storage && copy->sourceOffset + copy->size <= sBuf->storage->size() &&
                                copy->destinationOffset + copy->size <= dBuf->storage->size()) {
                                std::memcpy(dBuf->storage->data() + copy->destinationOffset, sBuf->storage->data() + copy->sourceOffset,
                                            static_cast<size_t>(copy->size));
                            }
                        }
                    }
                }
            }

            // Validate and stage readbacks.
            std::vector<CompletedReadback> stagedReadbacks;
            stagedReadbacks.reserve(readbacks.size());
            for (const auto &req : readbacks) {
                if (req.kind >= ReadbackKind::END)
                    return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid readback kind"}};
                CompletedReadback done{};
                done.requestId = req.requestId;
                done.succeeded = true;
                if (req.kind == ReadbackKind::BUFFER) {
                    const auto *buf = buffers.Find(req.buffer, deviceEpoch);
                    if (!buf)
                        return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle"}};
                    if (!req.size || req.offset > buf->desc.size || req.size > buf->desc.size - req.offset)
                        return SubmissionRejected{FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds"}};
                    const size_t resultBytes = static_cast<size_t>(std::min<uint64_t>(req.size, 16ull * 1024ull * 1024ull));
                    done.payload.assign(resultBytes, 0u);
                    if (buf->storage && req.offset < buf->storage->size()) {
                        const size_t copySize = static_cast<size_t>(std::min<uint64_t>(resultBytes, buf->storage->size() - req.offset));
                        std::memcpy(done.payload.data(), buf->storage->data() + req.offset, copySize);
                    }
                } else {
                    const auto *img = images.Find(req.image, deviceEpoch);
                    if (!img)
                        return SubmissionRejected{FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle"}};
                    if (auto err = ExtractImageReadbackSlice(img->desc, img->storage, req, done.payload))
                        return SubmissionRejected{std::move(*err)};
                }
                stagedReadbacks.push_back(std::move(done));
            }

            // Commit submission.
            const uint64_t serial = ++submittedSerial;
            token                 = {id.slot, serial};
            s.token               = token;
            s.pendingPresents.assign(presents.begin(), presents.end());
            for (const auto &item : presents) {
                if (auto *surf = surfaces.Find(item.surface, deviceEpoch)) {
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
                        it->second.snapshot.acceptedSerial = serial;
                        ++it->second.pending;
                    }
                }
                for (const auto &ic : sc.images) {
                    if (const auto it = trackedImages.find(ic.handle); it != trackedImages.end()) {
                        it->second.snapshot.accepted         = ic.final;
                        it->second.snapshot.acceptedContents = ic.contents;
                        it->second.snapshot.acceptedSerial   = serial;
                        ++it->second.pending;
                    }
                }
            }

            submittedFrames.push_back(MockSubmittedFrame{
                serial, id.graphId, frame->telemetry.livePasses, static_cast<uint32_t>(readbacks.size())});
            for (auto &rb : stagedReadbacks) {
                rb.completedSerial = serial;
                pendingReadbacks.push_back(std::move(rb));
            }
            s.retained = std::move(recorded);
            s.phase    = SlotPhase::SUBMITTED;

            if (config.autoCompleteOnSubmit) {
                completedSerial = serial;
                PromoteCompletedReadbacksLocked(serial);
                wakeup = wakeupCallback;
            }
        }
        if (wakeup)
            wakeup();
        return SubmissionAccepted{token};
    }

    std::variant<FrameError, uint64_t> MockRenderBackend::SubmitUploadBatch(const StreamingUploadBatch &batch) noexcept
    {
        std::function<void()> wakeup;
        uint64_t              serial = 0;
        {
            std::lock_guard lock(mutex);
            if (deviceLost)
                return MakeDeviceLostError();
            if (batch.queue >= QueueClass::END)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid upload queue class"};

            for (const auto &span : batch.buffers) {
                const auto *buf = buffers.Find(span.destination, deviceEpoch);
                if (!buf)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Upload references invalid or stale buffer handle"};
                if (!buf->desc.usage.TestBit(BufferUsageFlagBit::TRANSFER_DST))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer upload destination lacks TRANSFER_DST usage"};
                if (span.dstOffset > buf->desc.size || span.data.size() > buf->desc.size - span.dstOffset)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer upload span exceeds buffer bounds"};
            }
            for (const auto &span : batch.images) {
                const auto *img = images.Find(span.destination, deviceEpoch);
                if (!img)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Upload references invalid or stale image handle"};
                if (!img->desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload destination lacks TRANSFER_DST usage"};
                const auto &desc = img->desc;
                if (span.mipLevel >= desc.mipLevels || span.arrayLayer >= desc.arrayLayers || !span.imageExtent.width ||
                    !span.imageExtent.height || !span.imageExtent.depth)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload subresource or extent is invalid"};
                const uint32_t mipW = std::max(1u, desc.extent.width >> span.mipLevel);
                const uint32_t mipH = std::max(1u, desc.extent.height >> span.mipLevel);
                const uint32_t mipD = std::max(1u, desc.extent.depth >> span.mipLevel);
                if (span.imageOffset.x < 0 || span.imageOffset.y < 0 || span.imageOffset.z < 0 || uint32_t(span.imageOffset.x) >= mipW ||
                    uint32_t(span.imageOffset.y) >= mipH || uint32_t(span.imageOffset.z) >= mipD ||
                    span.imageExtent.width > mipW - uint32_t(span.imageOffset.x) ||
                    span.imageExtent.height > mipH - uint32_t(span.imageOffset.y) ||
                    span.imageExtent.depth > mipD - uint32_t(span.imageOffset.z))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload rectangle exceeds mip dimensions"};
                const auto    &fmt = GetImageFormatInfo(desc.format);
                if (!fmt.blockSize)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload format has zero block size"};
                const uint32_t bw  = std::max(1u, fmt.blockWidth);
                const uint32_t bh  = std::max(1u, fmt.blockHeight);
                if (bw > 1 || bh > 1) {
                    const bool badX = (uint32_t(span.imageOffset.x) % bw != 0) ||
                                      ((span.imageExtent.width % bw != 0) && (uint32_t(span.imageOffset.x) + span.imageExtent.width != mipW));
                    const bool badY = (uint32_t(span.imageOffset.y) % bh != 0) ||
                                      ((span.imageExtent.height % bh != 0) && (uint32_t(span.imageOffset.y) + span.imageExtent.height != mipH));
                    if (badX || badY)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compressed image upload requires block-aligned offset and extent"};
                }
                const uint64_t bx        = (uint64_t(span.imageExtent.width) + bw - 1u) / bw;
                const uint64_t by        = (uint64_t(span.imageExtent.height) + bh - 1u) / bh;
                const uint64_t tightRow  = bx * fmt.blockSize;
                const uint64_t totalRows = by * span.imageExtent.depth;
                if (span.rowPitch != 0u && span.rowPitch < tightRow)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload rowPitch is smaller than tight row bytes"};
                if (tightRow > 0u && totalRows > UINT64_MAX / tightRow)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload size overflows"};
                const uint64_t tightBytes = tightRow * totalRows;
                const uint64_t srcPitch   = span.rowPitch ? uint64_t(span.rowPitch) : tightRow;
                if (totalRows > 1u && srcPitch > (UINT64_MAX - tightRow) / (totalRows - 1u))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload strided size overflows"};
                const uint64_t neededBytes = totalRows > 0u ? ((totalRows - 1u) * srcPitch + tightRow) : 0u;
                if (span.data.size() < tightBytes || span.data.size() < neededBytes)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload payload is smaller than required image extent"};
            }

            for (const auto &span : batch.buffers) {
                auto *buf = buffers.Find(span.destination, deviceEpoch);
                if (!span.data.empty() && buf->storage && span.dstOffset + span.data.size() <= buf->storage->size())
                    std::memcpy(buf->storage->data() + span.dstOffset, span.data.data(), span.data.size());
            }
            for (const auto &span : batch.images) {
                auto                      *img = images.Find(span.destination, deviceEpoch);
                MockImageSubresourceLayout sub{};
                if (span.data.empty() || img->storage.empty() || !ComputeImageSubresourceLayout(img->desc, span.mipLevel, span.arrayLayer, sub))
                    continue;
                const uint64_t bx       = (uint64_t(span.imageExtent.width) + sub.blockWidth - 1) / sub.blockWidth;
                const uint64_t by       = (uint64_t(span.imageExtent.height) + sub.blockHeight - 1) / sub.blockHeight;
                const uint64_t tightRow = bx * sub.blockSize;
                const uint64_t srcPitch = span.rowPitch ? uint64_t(span.rowPitch) : tightRow;
                const uint64_t offBX    = uint64_t(span.imageOffset.x) / sub.blockWidth;
                const uint64_t offBY    = uint64_t(span.imageOffset.y) / sub.blockHeight;
                for (uint32_t z = 0; z < span.imageExtent.depth; ++z) {
                    for (uint64_t row = 0; row < by; ++row) {
                        const uint64_t srcOff = (uint64_t(z) * by + row) * srcPitch;
                        const uint64_t dstOff =
                            sub.offset + (uint64_t(span.imageOffset.z + z) * sub.rowCount + offBY + row) * sub.rowBytes + offBX * sub.blockSize;
                        if (srcOff >= span.data.size() || dstOff >= img->storage.size())
                            continue;
                        const size_t copyBytes =
                            static_cast<size_t>(std::min<uint64_t>({tightRow, span.data.size() - srcOff, img->storage.size() - dstOff}));
                        std::memcpy(img->storage.data() + dstOff, span.data.data() + srcOff, copyBytes);
                    }
                }
            }

            serial = ++submittedSerial;
            if (config.autoCompleteOnSubmit) {
                completedSerial = serial;
                PromoteCompletedReadbacksLocked(serial);
                wakeup = wakeupCallback;
            }
        }
        if (wakeup)
            wakeup();
        return serial;
    }

    std::variant<FrameError, uint64_t>
    MockRenderBackend::ExecuteFrame(const std::shared_ptr<const FrozenFrameGraph> &graph, std::span<const ReadbackRequest> readbacks) noexcept
    {
        uint32_t livePasses = 0;
        uint64_t graphId    = 0;
        if (graph) {
            graphId             = graph->GetId();
            const auto analyzed = AnalyzeFrameGraph(*graph);
            if (const auto *error = std::get_if<FrameError>(&analyzed))
                return *error;
            livePasses = static_cast<uint32_t>(std::get<FrameGraphAnalysis>(analyzed).livePasses.size());
        }

        std::function<void()> wakeup;
        uint64_t              serial = 0;
        {
            std::lock_guard lock(mutex);
            if (deviceLost)
                return MakeDeviceLostError();

            std::vector<CompletedReadback> stagedReadbacks;
            stagedReadbacks.reserve(readbacks.size());
            for (const auto &req : readbacks) {
                if (req.kind >= ReadbackKind::END)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid readback kind"};
                CompletedReadback done;
                done.requestId = req.requestId;
                done.succeeded = true;
                if (req.kind == ReadbackKind::BUFFER) {
                    const auto *buf = buffers.Find(req.buffer, deviceEpoch);
                    if (!buf)
                        return FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle"};
                    if (!req.size || req.offset > buf->desc.size || req.size > buf->desc.size - req.offset)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds"};
                    const size_t resultBytes = static_cast<size_t>(std::min<uint64_t>(req.size, 16ull * 1024ull * 1024ull));
                    done.payload.assign(resultBytes, 0u);
                    if (buf->storage && req.offset < buf->storage->size()) {
                        const size_t copySize = static_cast<size_t>(std::min<uint64_t>(resultBytes, buf->storage->size() - req.offset));
                        std::memcpy(done.payload.data(), buf->storage->data() + req.offset, copySize);
                    }
                } else {
                    const auto *img = images.Find(req.image, deviceEpoch);
                    if (!img)
                        return FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle"};
                    if (auto err = ExtractImageReadbackSlice(img->desc, img->storage, req, done.payload))
                        return std::move(*err);
                }
                stagedReadbacks.push_back(std::move(done));
            }

            serial = ++submittedSerial;
            submittedFrames.push_back(MockSubmittedFrame{serial, graphId, livePasses, static_cast<uint32_t>(readbacks.size())});
            for (auto &rb : stagedReadbacks) {
                rb.completedSerial = serial;
                pendingReadbacks.push_back(std::move(rb));
            }

            if (config.autoCompleteOnSubmit) {
                completedSerial = serial;
                PromoteCompletedReadbacksLocked(serial);
                wakeup = wakeupCallback;
            }
        }
        if (wakeup)
            wakeup();
        return serial;
    }

    size_t MockRenderBackend::PollCompletedFrames(std::span<FrameCompletion> destination) noexcept
    {
        std::lock_guard lock(mutex);
        size_t          written = 0;
        for (auto &s : slots) {
            if (written == destination.size())
                break;
            if (!s.retained || s.reported)
                continue;
            const bool ready = deviceLost || s.token.serial <= completedSerial;
            if (!ready)
                continue;

            auto &out      = destination[written++];
            out.token      = s.token;
            out.error      = {};
            out.gpuProfile = {};
            out.telemetry  = {};
            s.reported     = true;

            if (deviceLost) {
                out.status = FrameCompletionStatus::DEVICE_LOST;
                out.error  = MakeDeviceLostError();
                s.phase    = SlotPhase::QUARANTINED;
                continue;
            }

            out.status       = FrameCompletionStatus::COMPLETE;
            const auto &rec  = static_cast<const MockRecordedFrame &>(*s.retained);
            out.telemetry    = rec.telemetry;
            if (gpuProfiling) {
                FrameGpuProfile prof{};
                prof.totalMilliseconds = 0.25;
                out.gpuProfile         = std::move(prof);
            }
            if (rec.stateChanges) {
                const auto &sc = *static_cast<const MockStateChanges *>(rec.stateChanges.get());
                for (const auto &bc : sc.buffers) {
                    if (const auto it = trackedBuffers.find(bc.handle); it != trackedBuffers.end()) {
                        if (it->second.pending > 0)
                            --it->second.pending;
                        if (s.token.serial > it->second.snapshot.completedSerial) {
                            it->second.snapshot.completed       = bc.final;
                            it->second.snapshot.completedSerial = s.token.serial;
                        }
                        if (it->second.destroyed && it->second.pending == 0 &&
                            it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial)
                            trackedBuffers.erase(it);
                    }
                }
                for (const auto &ic : sc.images) {
                    if (const auto it = trackedImages.find(ic.handle); it != trackedImages.end()) {
                        if (it->second.pending > 0)
                            --it->second.pending;
                        if (s.token.serial > it->second.snapshot.completedSerial) {
                            it->second.snapshot.completed         = ic.final;
                            it->second.snapshot.completedContents = ic.contents;
                            it->second.snapshot.completedSerial   = s.token.serial;
                        }
                        if (it->second.destroyed && it->second.pending == 0 &&
                            it->second.snapshot.acceptedSerial == it->second.snapshot.completedSerial) {
                            trackedImageSubresources -= it->second.subresourceCount;
                            trackedImages.erase(it);
                        }
                    }
                }
            }
            for (const auto &p : s.pendingPresents) {
                if (auto *surf = surfaces.Find(p.surface, deviceEpoch)) {
                    for (auto it = surf->activeAcquires.begin(); it != surf->activeAcquires.end(); ++it) {
                        if (it->acquireSerial == p.acquireSerial) {
                            images.Destroy(it->imageHandle, deviceEpoch);
                            surf->activeAcquires.erase(it);
                            break;
                        }
                    }
                }
            }
            s.pendingPresents.clear();
            s.retained.reset();
            s.phase = SlotPhase::IDLE;
        }
        return written;
    }

    uint64_t MockRenderBackend::PollCompletedSerial() const noexcept
    {
        std::lock_guard lock(mutex);
        return completedSerial;
    }

    std::vector<CompletedReadback> MockRenderBackend::ConsumeCompletedReadbacks() noexcept
    {
        std::lock_guard                lock(mutex);
        std::vector<CompletedReadback> out;
        out.swap(readyReadbacks);
        return out;
    }

    void MockRenderBackend::SetWakeupCallback(std::function<void()> callback)
    {
        std::lock_guard lock(mutex);
        wakeupCallback = std::move(callback);
    }

    bool MockRenderBackend::SetGpuProfilingEnabled(bool enabled) noexcept
    {
        std::lock_guard lock(mutex);
        gpuProfiling = enabled;
        return true;
    }

    bool MockRenderBackend::IsGpuProfilingEnabled() const noexcept
    {
        std::lock_guard lock(mutex);
        return gpuProfiling;
    }

    bool MockRenderBackend::SetTransientAliasingMode(TransientAliasingMode mode) noexcept
    {
        if (!IsValidTransientAliasingMode(mode))
            return false;
        std::lock_guard lock(mutex);
        aliasingMode = mode;
        return true;
    }

    TransientAliasingMode MockRenderBackend::GetTransientAliasingMode() const noexcept
    {
        std::lock_guard lock(mutex);
        return aliasingMode;
    }

    void MockRenderBackend::WaitIdle() noexcept
    {
        DrainAllAsyncJobs();
        uint64_t target = 0;
        bool     lost   = false;
        {
            std::lock_guard lock(mutex);
            lost   = deviceLost;
            target = submittedSerial;
        }
        // Promote completed serials and readbacks while preserving unread FrameCompletion records.
        if (!lost)
            CompleteUpTo(target);
        std::vector<std::unique_ptr<RecordedFrame>> retiredFrames;
        {
            std::lock_guard lock(mutex);
            for (auto &s : slots) {
                if (s.phase == SlotPhase::QUARANTINED && s.retained) {
                    s.reported = true;
                    retiredFrames.push_back(std::move(s.retained));
                }
            }
        }
    }

    void MockRenderBackend::PromoteCompletedReadbacksLocked(uint64_t serial)
    {
        std::vector<CompletedReadback> remaining;
        remaining.reserve(pendingReadbacks.size());
        for (auto &rb : pendingReadbacks) {
            if (rb.completedSerial <= serial)
                readyReadbacks.push_back(std::move(rb));
            else
                remaining.push_back(std::move(rb));
        }
        pendingReadbacks.swap(remaining);
    }

    void MockRenderBackend::CompleteUpTo(uint64_t serial) noexcept
    {
        std::function<void()> wakeup;
        {
            std::lock_guard lock(mutex);
            const uint64_t  clamped = std::min(serial, submittedSerial);
            if (clamped > completedSerial) {
                completedSerial = clamped;
                PromoteCompletedReadbacksLocked(completedSerial);
                wakeup = wakeupCallback;
            }
        }
        if (wakeup)
            wakeup();
    }

    void MockRenderBackend::InjectDeviceLost(std::string reason)
    {
        std::function<void()> wakeup;
        {
            std::lock_guard lock(mutex);
            deviceLost       = true;
            deviceLostReason = std::move(reason);
            for (auto &rb : pendingReadbacks) {
                rb.succeeded = false;
                rb.error     = MakeDeviceLostError();
                rb.payload.clear();
                readyReadbacks.push_back(std::move(rb));
            }
            pendingReadbacks.clear();
            wakeup = wakeupCallback;
        }
        if (wakeup)
            wakeup();
    }

    void MockRenderBackend::ResetDeviceEpoch() noexcept
    {
        DrainAllAsyncJobs();
        std::lock_guard lock(mutex);
        for (auto &slot : slots) {
            if (slot.uploadArena)
                slot.uploadArena->Reset();
        }
        deviceEpoch = NextBackendDeviceEpoch();
        deviceLost = false;
        deviceLostReason.clear();
        buffers.Clear();
        images.Clear();
        samplers.Clear();
        shaders.Clear();
        surfaces.Clear();
        bindless.Clear();
        trackedBuffers.clear();
        trackedImages.clear();
        trackedImageSubresources = 0;
        pendingReadbacks.clear();
        readyReadbacks.clear();
        InitSlotsLocked();
    }

    bool MockRenderBackend::IsDeviceLost() const noexcept
    {
        std::lock_guard lock(mutex);
        return deviceLost;
    }

    uint64_t MockRenderBackend::GetLastSubmittedSerial() const noexcept
    {
        std::lock_guard lock(mutex);
        return submittedSerial;
    }

    MockLiveResourceCounts MockRenderBackend::GetLiveResourceCounts() const noexcept
    {
        std::lock_guard lock(mutex);
        uint32_t        userBuffers = 0;
        const_cast<BackendSlotTable<BufferHandleTag, MockBuffer> &>(buffers).ForEachAlive([&](BufferHandle, const MockBuffer &b) {
            if (!b.internalUploadPage)
                ++userBuffers;
        });
        uint32_t userImages = 0;
        const_cast<BackendSlotTable<ImageHandleTag, MockImage> &>(images).ForEachAlive([&](ImageHandle, const MockImage &img) {
            if (!img.surfaceOwned)
                ++userImages;
        });
        return {userBuffers, userImages, samplers.AliveCount(), shaders.AliveCount(), surfaces.AliveCount(), bindless.LiveTotalCount()};
    }

    std::vector<MockSubmittedFrame> MockRenderBackend::GetSubmittedFrames() const
    {
        std::lock_guard lock(mutex);
        return submittedFrames;
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockBuffer(BufferHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *buf = buffers.Find(handle, deviceEpoch);
        if (!buf)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        return buf->storage ? *buf->storage : std::vector<uint8_t>{};
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockImage(ImageHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *img = images.Find(handle, deviceEpoch);
        if (!img)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        return img->storage;
    }

} // namespace sky::aurora
