#include <common/MockRenderBackend.h>

#include <algorithm>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <cmath>
#include <cstring>

namespace sky::aurora {

    namespace {
        uint64_t ComputeImageStorageBytes(const BackendImageDesc &desc) noexcept
        {
            const auto    &fmt = GetImageFormatInfo(desc.format);
            const uint32_t bw  = std::max(1u, fmt.blockWidth);
            const uint32_t bh  = std::max(1u, fmt.blockHeight);
            if (!fmt.blockSize || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers)
                return 0;
            uint64_t total = 0;
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
                const uint64_t w  = std::max(1u, desc.extent.width >> mip);
                const uint64_t h  = std::max(1u, desc.extent.height >> mip);
                const uint64_t d  = std::max(1u, desc.extent.depth >> mip);
                const uint64_t bx = (w + bw - 1) / bw;
                const uint64_t by = (h + bh - 1) / bh;
                const uint64_t layerBytes = bx * by * d * fmt.blockSize;
                total += layerBytes * desc.arrayLayers;
            }
            return total;
        }

        bool IsValidImageType(ImageType type) noexcept
        {
            return type == ImageType::IMAGE_1D || type == ImageType::IMAGE_2D || type == ImageType::IMAGE_3D;
        }

        bool IsValidMemoryType(MemoryType memory) noexcept
        {
            return memory == MemoryType::GPU_ONLY || memory == MemoryType::CPU_ONLY || memory == MemoryType::CPU_TO_GPU ||
                   memory == MemoryType::GPU_TO_CPU;
        }

        bool IsValidSamplerDesc(const BackendSamplerDesc &d) noexcept
        {
            return d.minFilter < Filter::END && d.magFilter < Filter::END && d.mipmapMode < MipFilter::END &&
                   d.addressModeU < WrapMode::END && d.addressModeV < WrapMode::END && d.addressModeW < WrapMode::END &&
                   std::isfinite(d.minLod) && std::isfinite(d.maxLod) && std::isfinite(d.maxAnisotropy) &&
                   d.minLod >= 0.f && d.maxLod >= d.minLod && d.maxAnisotropy >= 1.f;
        }
    } // namespace

    MockRenderBackend::MockRenderBackend(MockRenderBackendConfig cfg) : config(std::move(cfg)) {}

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

    std::variant<FrameError, BufferHandle> MockRenderBackend::CreateBuffer(const BackendBufferDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!desc.size || !desc.usage || !IsValidMemoryType(desc.memory))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock buffer descriptor"};
        MockBuffer buf;
        buf.desc = desc;
        buf.desc.debugName = nullptr;
        buf.storage.assign(static_cast<size_t>(std::min<uint64_t>(desc.size, 16ull * 1024 * 1024)), 0u);
        return buffers.Allocate(deviceEpoch, std::move(buf));
    }

    FrameOperationResult MockRenderBackend::DestroyBuffer(BufferHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!buffers.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        return FrameOperationComplete{};
    }

    std::variant<FrameError, ImageHandle> MockRenderBackend::CreateImage(const BackendImageDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (desc.format == PixelFormat::UNDEFINED || desc.format >= PixelFormat::MAX || !IsValidImageType(desc.imageType) ||
            !IsValidMemoryType(desc.memory) || !desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels ||
            !desc.arrayLayers || !desc.usage)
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
        if (!images.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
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
        if (desc.stages.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader requires at least one stage artifact"};
        return shaders.Allocate(deviceEpoch, MockShader{desc.reflection});
    }

    FrameOperationResult MockRenderBackend::DestroyShader(ShaderHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!shaders.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch shader handle"};
        return FrameOperationComplete{};
    }

    std::variant<FrameError, SurfaceHandle> MockRenderBackend::CreateSurface(const BackendSurfaceDesc &desc) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!desc.width || !desc.height || !desc.imageCount || desc.preferredFormat == PixelFormat::UNDEFINED ||
            desc.preferredFormat >= PixelFormat::MAX)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid mock surface descriptor"};
        return surfaces.Allocate(deviceEpoch, MockSurface{desc});
    }

    FrameOperationResult MockRenderBackend::ResizeSurface(SurfaceHandle handle, uint32_t width, uint32_t height) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!width || !height)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Surface dimensions must be nonzero"};
        auto *slot = surfaces.Find(handle, deviceEpoch);
        if (!slot)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle"};
        slot->payload.desc.width  = width;
        slot->payload.desc.height = height;
        return FrameOperationComplete{};
    }

    FrameOperationResult MockRenderBackend::DestroySurface(SurfaceHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!surfaces.Destroy(handle, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch surface handle"};
        return FrameOperationComplete{};
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessImage(ImageHandle image, BindlessResourceKind kind) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        if (!images.Find(image, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        uint32_t idx = 0;
        if (!bindlessFreeList.empty()) {
            idx = bindlessFreeList.back();
            bindlessFreeList.pop_back();
        } else {
            if (bindlessSlots.size() >= config.capabilities.maxBindlessResources)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Bindless resource table exhausted"};
            idx = static_cast<uint32_t>(bindlessSlots.size());
            bindlessSlots.emplace_back();
        }
        auto &entry  = bindlessSlots[idx];
        entry.kind   = kind;
        entry.resIdx = image.index;
        entry.resGen = image.generation;
        entry.alive  = true;
        ++aliveBindless;
        return BindlessHandle{idx, entry.slotGen};
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessBuffer(BufferHandle buffer, BindlessResourceKind kind) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        if (!buffers.Find(buffer, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        uint32_t idx = 0;
        if (!bindlessFreeList.empty()) {
            idx = bindlessFreeList.back();
            bindlessFreeList.pop_back();
        } else {
            if (bindlessSlots.size() >= config.capabilities.maxBindlessResources)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Bindless resource table exhausted"};
            idx = static_cast<uint32_t>(bindlessSlots.size());
            bindlessSlots.emplace_back();
        }
        auto &entry  = bindlessSlots[idx];
        entry.kind   = kind;
        entry.resIdx = buffer.index;
        entry.resGen = buffer.generation;
        entry.alive  = true;
        ++aliveBindless;
        return BindlessHandle{idx, entry.slotGen};
    }

    std::variant<FrameError, BindlessHandle> MockRenderBackend::RegisterBindlessSampler(SamplerHandle sampler) noexcept
    {
        std::lock_guard lock(mutex);
        if (deviceLost)
            return MakeDeviceLostError();
        if (!samplers.Find(sampler, deviceEpoch))
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch sampler handle"};
        uint32_t idx = 0;
        if (!bindlessFreeList.empty()) {
            idx = bindlessFreeList.back();
            bindlessFreeList.pop_back();
        } else {
            if (bindlessSlots.size() >= config.capabilities.maxBindlessResources)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Bindless resource table exhausted"};
            idx = static_cast<uint32_t>(bindlessSlots.size());
            bindlessSlots.emplace_back();
        }
        auto &entry  = bindlessSlots[idx];
        entry.kind   = BindlessResourceKind::SAMPLER;
        entry.resIdx = sampler.index;
        entry.resGen = sampler.generation;
        entry.alive  = true;
        ++aliveBindless;
        return BindlessHandle{idx, entry.slotGen};
    }

    FrameOperationResult MockRenderBackend::UnregisterBindless(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(mutex);
        if (!handle.IsValid() || handle.index >= bindlessSlots.size())
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid bindless handle"};
        auto &entry = bindlessSlots[handle.index];
        if (!entry.alive || entry.slotGen != handle.generation)
            return FrameError{FrameErrorCode::STALE_LEASE, "Stale bindless handle"};
        entry.alive   = false;
        entry.slotGen = entry.slotGen == UINT32_MAX ? 1u : entry.slotGen + 1u;
        bindlessFreeList.push_back(handle.index);
        --aliveBindless;
        return FrameOperationComplete{};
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

            // Validate the full batch atomically before mutating shadow memory.
            for (const auto &span : batch.buffers) {
                const auto *slot = buffers.Find(span.destination, deviceEpoch);
                if (!slot)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Upload references invalid or stale buffer handle"};
                if (span.dstOffset > slot->payload.desc.size || span.data.size() > slot->payload.desc.size - span.dstOffset)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer upload span exceeds buffer bounds"};
            }
            for (const auto &span : batch.images) {
                const auto *slot = images.Find(span.destination, deviceEpoch);
                if (!slot)
                    return FrameError{FrameErrorCode::STALE_LEASE, "Upload references invalid or stale image handle"};
                const auto &desc = slot->payload.desc;
                if (span.mipLevel >= desc.mipLevels || span.arrayLayer >= desc.arrayLayers || !span.imageExtent.width ||
                    !span.imageExtent.height || !span.imageExtent.depth)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload subresource or extent is invalid"};
                const uint32_t mipW = std::max(1u, desc.extent.width >> span.mipLevel);
                const uint32_t mipH = std::max(1u, desc.extent.height >> span.mipLevel);
                if (span.imageOffset.x < 0 || span.imageOffset.y < 0 || uint32_t(span.imageOffset.x) >= mipW ||
                    uint32_t(span.imageOffset.y) >= mipH || span.imageExtent.width > mipW - uint32_t(span.imageOffset.x) ||
                    span.imageExtent.height > mipH - uint32_t(span.imageOffset.y))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image upload rectangle exceeds mip dimensions"};
                const auto    &fmt = GetImageFormatInfo(desc.format);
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
            }

            for (const auto &span : batch.buffers) {
                auto *slot = buffers.Find(span.destination, deviceEpoch);
                if (!span.data.empty() && span.dstOffset + span.data.size() <= slot->payload.storage.size())
                    std::memcpy(slot->payload.storage.data() + span.dstOffset, span.data.data(), span.data.size());
            }
            for (const auto &span : batch.images) {
                auto *slot = images.Find(span.destination, deviceEpoch);
                if (!span.data.empty() && !slot->payload.storage.empty()) {
                    const size_t copyBytes = std::min(span.data.size(), slot->payload.storage.size());
                    std::memcpy(slot->payload.storage.data(), span.data.data(), copyBytes);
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
                    const auto *slot = buffers.Find(req.buffer, deviceEpoch);
                    if (!slot)
                        return FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale buffer handle"};
                    if (!req.size || req.offset > slot->payload.desc.size || req.size > slot->payload.desc.size - req.offset)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer readback range exceeds buffer bounds"};
                    const size_t copySize = static_cast<size_t>(std::min<uint64_t>(req.size, slot->payload.storage.size() - req.offset));
                    done.payload.assign(slot->payload.storage.begin() + static_cast<ptrdiff_t>(req.offset),
                                        slot->payload.storage.begin() + static_cast<ptrdiff_t>(req.offset + copySize));
                } else {
                    const auto *slot = images.Find(req.image, deviceEpoch);
                    if (!slot)
                        return FrameError{FrameErrorCode::STALE_LEASE, "Readback references invalid or stale image handle"};
                    done.payload = slot->payload.storage;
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

    void MockRenderBackend::WaitIdle() noexcept
    {
        uint64_t target = 0;
        {
            std::lock_guard lock(mutex);
            target = submittedSerial;
        }
        CompleteUpTo(target);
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
        std::lock_guard lock(mutex);
        deviceEpoch = deviceEpoch == UINT32_MAX ? 1u : deviceEpoch + 1u;
        deviceLost  = false;
        deviceLostReason.clear();
        buffers.Clear();
        images.Clear();
        samplers.Clear();
        shaders.Clear();
        surfaces.Clear();
        bindlessSlots.clear();
        bindlessFreeList.clear();
        aliveBindless = 0;
        pendingReadbacks.clear();
        readyReadbacks.clear();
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
        return {buffers.aliveCount, images.aliveCount, samplers.aliveCount, shaders.aliveCount, surfaces.aliveCount, aliveBindless};
    }

    std::vector<MockSubmittedFrame> MockRenderBackend::GetSubmittedFrames() const
    {
        std::lock_guard lock(mutex);
        return submittedFrames;
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockBuffer(BufferHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *slot = buffers.Find(handle, deviceEpoch);
        if (!slot)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch buffer handle"};
        return slot->payload.storage;
    }

    std::variant<FrameError, std::vector<uint8_t>> MockRenderBackend::ReadMockImage(ImageHandle handle) const noexcept
    {
        std::lock_guard lock(mutex);
        const auto     *slot = images.Find(handle, deviceEpoch);
        if (!slot)
            return FrameError{FrameErrorCode::STALE_LEASE, "Invalid, stale, or foreign-epoch image handle"};
        return slot->payload.storage;
    }

} // namespace sky::aurora
