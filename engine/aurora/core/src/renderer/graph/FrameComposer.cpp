//
// Created on 2026/10/17.
//

#include "graph/FrameComposer.h"
#include "frame/ViewportMapping.h"
#include "resource/RenderResourceManager.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <numeric>
#include <set>

namespace sky::aurora {
    FrameOperationResult FrameComposer::CollectImageStatistics(FrameImageStatisticsRequest request)
    {
        constexpr uint64_t budget = 64ull * 1024 * 1024;
        const uint64_t     pixels = uint64_t(request.extent.width) * request.extent.height;
        if (request.feature.Empty() || !request.view.IsValid() || !pixels || request.values.size() > 16)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid image statistics request"};
        if (pixels > budget / 4 || statisticsBytes > budget - pixels * 4 || scratch.imageStatistics.size() >= 64)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Image statistics readback budget exhausted"};
        // Reject before importing the readback buffer so a failed copy leaves no unbudgeted allocation.
        if (const auto error = builder.CheckPassCapacity())
            return *error;
        const auto source = builder.GetImageDescriptor(request.image);
        if (!source || source->format != PixelFormat::RGBA8_UNORM || source->samples != SampleCount::X1 ||
            source->extent.width != request.extent.width || source->extent.height != request.extent.height || source->extent.depth != 1 ||
            !source->usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image statistics require a matching transferable RGBA8_UNORM image"};
        if (std::ranges::any_of(scratch.imageStatistics, [&](const auto &entry) {
                return entry.statistics.feature == request.feature && entry.statistics.view == request.view;
            }))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate image statistics request"};
        BackendBufferDesc descriptor{};
        descriptor.size   = pixels * 4;
        descriptor.usage  = BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;
        descriptor.memory = MemoryType::GPU_ONLY;
        auto created      = backend.CreateBuffer(descriptor);
        if (const auto *error = std::get_if<FrameError>(&created))
            return *error;
        const auto bufHandle = std::get<BufferHandle>(created);
        auto       bufOwner  = MakeOwnedBufferToken(anchor, bufHandle);
        const auto imported  = builder.Import(bufHandle, descriptor.size, descriptor.usage, CopyBufferState::COMMON, CopyBufferState::COPY_SOURCE, false);
        if (const auto *error = std::get_if<FrameError>(&imported)) {
            if (!bufOwner)
                (void)backend.DestroyBuffer(bufHandle);
            return *error;
        }
        BufferImageCopyPass copy;
        copy.buffer             = std::get<GraphBufferHandle>(imported);
        copy.image              = request.image;
        copy.direction          = ImageCopyDirection::IMAGE_TO_BUFFER;
        copy.region.subRange    = {0, 0, 1, AspectFlagBit::COLOR_BIT};
        copy.region.imageExtent = {request.extent.width, request.extent.height, 1};
        copy.sideEffect         = true;
        const auto copied       = builder.Copy(copy);
        if (const auto *error = std::get_if<FrameError>(&copied)) {
            if (!bufOwner)
                (void)backend.DestroyBuffer(bufHandle);
            return *error;
        }
        FrameImageStatistics statistics;
        statistics.feature = request.feature;
        statistics.view    = request.view;
        statistics.extent  = request.extent;
        statistics.values  = std::move(request.values);
        scratch.imageStatistics.push_back({std::move(statistics), bufHandle, descriptor.size, 0, std::move(bufOwner)});
        statisticsBytes += descriptor.size;
        return FrameOperationComplete{};
    }

    std::vector<PendingImageStatistics> FrameComposer::TakeImageStatistics()
    {
        statisticsBytes = 0;
        std::vector<PendingImageStatistics> result;
        result.reserve(scratch.imageStatistics.size());
        result.assign(std::make_move_iterator(scratch.imageStatistics.begin()), std::make_move_iterator(scratch.imageStatistics.end()));
        scratch.imageStatistics.clear();
        return result;
    }

    namespace {
        bool SupportedResource(ShaderResourceType type, bool compute)
        {
            switch (type) {
            case ShaderResourceType::UNIFORM_BUFFER:
            case ShaderResourceType::UNIFORM_BUFFER_DYNAMIC:
            case ShaderResourceType::SAMPLED_IMAGE:
            case ShaderResourceType::SAMPLER: return true;
            case ShaderResourceType::INPUT_ATTACHMENT: return !compute;
            case ShaderResourceType::STORAGE_BUFFER:
            case ShaderResourceType::STORAGE_BUFFER_DYNAMIC:
            case ShaderResourceType::STORAGE_IMAGE: return compute;
            default: return false;
            }
        }
    } // namespace

    std::optional<FrameError> ValidateFrameShader(const RenderTechniqueData &source)
    {
        const auto invalid = [](const char *message) { return FrameError{FrameErrorCode::INVALID_ARGUMENT, message}; };
        const bool compute = source.compute != nullptr;
        if (compute ? (source.vertex || source.fragment) : (!source.vertex || !source.fragment)) {
            return invalid("Technique requires complete graphics or compute artifacts exclusively");
        }
        for (const auto &range : source.reflection.pushConstants) {
            if (!range.size || (range.offset % 4u) != 0u || (range.size % 4u) != 0u || range.offset > MAX_PUSH_CONSTANT_BYTES ||
                range.size > MAX_PUSH_CONSTANT_BYTES - range.offset) {
                return invalid("Technique push constant range exceeds 128 bytes or 4-byte alignment");
            }
        }
        ShaderReflection linked;
        std::string      message;
        for (const auto &artifact : {source.vertex, source.fragment, source.compute}) {
            if (artifact && (!ValidateShaderArtifact(*artifact, message) || !MergeShaderReflections(artifact->reflection, linked, message))) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, std::move(message)};
            }
        }
        for (const auto &policy : source.bindingPolicies) {
            auto found = std::find_if(linked.resources.begin(), linked.resources.end(),
                                      [&](const auto &resource) { return resource.set == policy.set && resource.binding == policy.binding; });
            if (found == linked.resources.end() || found->type != ShaderResourceType::UNIFORM_BUFFER ||
                policy.type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC)
                return invalid("Invalid technique binding policy");
            found->type = policy.type;
        }
        if (ShaderReflectionFingerprint(linked) != ShaderReflectionFingerprint(source.reflection))
            return invalid("Technique reflection does not match its stage artifacts");
        std::set<std::pair<uint32_t, uint32_t>> resources, blocks;
        for (const auto &resource : source.reflection.resources) {
            if (resource.set >= MAX_SHADER_SETS || resource.count != 1 || resource.descriptorArray ||
                !resources.emplace(resource.set, resource.binding).second)
                return invalid("Technique resource declarations require unique scalar Global/Pass/Batch bindings");
            if (!SupportedResource(resource.type, compute) &&
                !(resource.type == ShaderResourceType::STORAGE_BUFFER && resource.access == ShaderResourceAccess::READ_ONLY &&
                  resource.bufferKind == ShaderBufferKind::STRUCTURED && resource.elementStride)) {
                return invalid("Unsupported technique resource binding type");
            }
        }
        for (const auto &block : source.reflection.blocks) {
            const auto resource = std::find_if(source.reflection.resources.begin(), source.reflection.resources.end(),
                                               [&](const auto &item) { return item.set == block.set && item.binding == block.binding; });
            if (!block.size || resource == source.reflection.resources.end() ||
                (resource->type != ShaderResourceType::UNIFORM_BUFFER && resource->type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) ||
                !blocks.emplace(block.set, block.binding).second)
                return invalid("Technique block has no matching uniform resource");
            if (std::ranges::any_of(block.members, [&](const auto &member) {
                    return !member.size || member.offset > block.size || member.size > block.size - member.offset;
                })) {
                return invalid("Technique uniform member exceeds its reflected block");
            }
        }
        for (const auto &resource : source.reflection.resources)
            if ((resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) &&
                !blocks.contains({resource.set, resource.binding}))
                return invalid("Technique uniform resource requires a reflected block");
        return {};
    }

    std::variant<FrameError, ShaderHandle> CreateFrameShader(IRenderBackend &backend, const RenderTechniqueData &source)
    {
        if (const auto error = ValidateFrameShader(source))
            return *error;
        if (backend.GetAPI() != API::DEFAULT && source.backend != backend.GetAPI()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader artifact backend does not match the active backend"};
        }
        BackendShaderDesc desc{};
        if (source.vertex)
            desc.stages.push_back(source.vertex);
        if (source.fragment)
            desc.stages.push_back(source.fragment);
        if (source.compute)
            desc.stages.push_back(source.compute);
        desc.reflection       = source.reflection;
        desc.bindingPolicies  = source.bindingPolicies;
        desc.parameterAliases = source.parameterAliases;
        if (!source.specialization.entries.empty())
            desc.specialization = source.specialization;
        return backend.CreateShader(desc);
    }

    bool FrameSamplerCache::Key::operator<(const Key &other) const noexcept
    {
        return std::tie(magFilter, minFilter, mipmapMode, addressModeU, addressModeV, addressModeW, minLodBits, maxLodBits, maxAnisotropyBits,
                        anisotropyEnable) <
               std::tie(other.magFilter, other.minFilter, other.mipmapMode, other.addressModeU, other.addressModeV, other.addressModeW,
                        other.minLodBits, other.maxLodBits, other.maxAnisotropyBits, other.anisotropyEnable);
    }

    std::variant<FrameError, SamplerHandle> FrameSamplerCache::Acquire(IRenderBackend &backend, const Sampler::Descriptor &desc)
    {
        if (owner != &backend) {
            Clear(false);
            owner = &backend;
        }
        const auto  floatBits      = [](float v) { return std::bit_cast<uint32_t>(v == 0.f ? 0.f : v); };
        const float effectiveAniso = desc.anisotropyEnable ? desc.maxAnisotropy : 0.f;
        const bool  cacheable      = std::isfinite(desc.minLod) && std::isfinite(desc.maxLod) && std::isfinite(effectiveAniso);
        const Key   key{desc.magFilter,        desc.minFilter,           desc.mipmapMode,            desc.addressModeU, desc.addressModeV,
                        desc.addressModeW,     floatBits(desc.minLod),   floatBits(desc.maxLod),     floatBits(effectiveAniso),
                        desc.anisotropyEnable};
        if (cacheable) {
            if (const auto found = entries.find(key); found != entries.end()) {
                lru.splice(lru.begin(), lru, found->second);
                return found->second->second;
            }
        }
        BackendSamplerDesc bdesc{};
        bdesc.magFilter        = desc.magFilter;
        bdesc.minFilter        = desc.minFilter;
        bdesc.mipmapMode       = desc.mipmapMode;
        bdesc.addressModeU     = desc.addressModeU;
        bdesc.addressModeV     = desc.addressModeV;
        bdesc.addressModeW     = desc.addressModeW;
        bdesc.minLod           = desc.minLod;
        bdesc.maxLod           = desc.maxLod;
        bdesc.maxAnisotropy    = desc.maxAnisotropy;
        bdesc.anisotropyEnable = desc.anisotropyEnable;
        auto created           = backend.CreateSampler(bdesc);
        if (const auto *error = std::get_if<FrameError>(&created))
            return *error;
        const auto sampler = std::get<SamplerHandle>(created);
        if (cacheable) {
            constexpr size_t kMaxEntries = 1024;
            if (entries.size() >= kMaxEntries && !lru.empty()) {
                const SamplerHandle evicted = lru.back().second;
                entries.erase(lru.back().first);
                lru.pop_back();
                const RetireSet retire = backend.CaptureRetireSet();
                if (backend.IsRetired(retire)) {
                    (void)backend.DestroySampler(evicted);
                } else {
                    IRenderBackend *raw = &backend;
                    backend.EnqueueRetire(retire, [raw, evicted]() { (void)raw->DestroySampler(evicted); });
                }
            }
            lru.emplace_front(key, sampler);
            entries.emplace(key, lru.begin());
        }
        return sampler;
    }

    void FrameSamplerCache::Clear(bool backendIsIdle) noexcept
    {
        if (owner != nullptr && !lru.empty()) {
            const RetireSet retire    = backendIsIdle ? RetireSet{} : owner->CaptureRetireSet();
            const bool      immediate = backendIsIdle || owner->IsRetired(retire);
            IRenderBackend *raw       = owner;
            for (const auto &entry : lru) {
                if (immediate) {
                    (void)owner->DestroySampler(entry.second);
                } else {
                    owner->EnqueueRetire(retire, [raw, smp = entry.second]() { (void)raw->DestroySampler(smp); });
                }
            }
        }
        entries.clear();
        lru.clear();
        owner = nullptr;
    }

    FrameComposer::FrameComposer(IRenderBackend                        &backend,
                                 FrameGraphBuilder                     &builder,
                                 const FrameBuildInputs                &inputs,
                                 FrameSamplerCache                     *samplers,
                                 std::shared_ptr<BackendLifetimeAnchor> anchor,
                                 RenderResourceManager                 *resourceManager,
                                 FeatureResourceTracker                *featureResources,
                                 IFrameContext                         *frameContext,
                                 FrameComposerScratch                  *externalScratch)
        : backend(backend),
          frameContext(frameContext),
          builder(builder),
          inputs(inputs),
          externalSamplers(samplers),
          anchor(std::move(anchor)),
          scratch(externalScratch ? *externalScratch : localScratch),
          resources(resourceManager),
          featureResources(featureResources)
    {
        if (externalScratch != nullptr) {
            externalScratch->ResetKeepingCapacity();
        }
    }

    SyncPoint FrameComposer::CurrentSyncPoint() const noexcept
    {
        if (frameContext == nullptr || !inputs.slot.IsValid()) {
            return {};
        }
        const TimelineId timeline = frameContext->GetTimelineId();
        const uint64_t   value    = frameContext->ExpectedValue(inputs.slot);
        return (timeline != INVALID_TIMELINE_ID && value != 0u) ? SyncPoint{timeline, value} : SyncPoint{};
    }

    std::optional<FrameError> FrameComposer::RegisterShaderMeta(ShaderHandle handle)
    {
        if (!handle.IsValid())
            return {};
        const auto refl = backend.GetShaderReflection(handle);
        if (!refl)
            return {};
        const auto res = builder.RegisterShaderMetadata(handle, refl);
        if (const auto *err = std::get_if<FrameError>(&res))
            return *err;
        return {};
    }

    std::optional<FrameError> FrameComposer::RegisterSamplerMeta(SamplerHandle handle)
    {
        if (!handle.IsValid())
            return {};
        const auto desc = backend.GetSamplerDesc(handle);
        if (!desc)
            return {};
        const auto res = builder.RegisterSamplerMetadata(handle, *desc);
        if (const auto *err = std::get_if<FrameError>(&res))
            return *err;
        return {};
    }

    std::optional<FrameError> FrameComposer::RegisterGroupsMeta(const FrameBindingGroups &groups)
    {
        for (const auto &use : groups) {
            if (!use.group)
                continue;
            const auto &gdata = use.group->GetData();
            if (auto err = RegisterShaderMeta(gdata.layoutOwner))
                return err;
            for (const auto &smp : gdata.samplers) {
                if (auto err = RegisterSamplerMeta(smp.sampler))
                    return err;
            }
        }
        return {};
    }

    std::optional<GraphImageHandle> FrameComposer::ResolveImage(const RenderResourceKey &key) const
    {
        if (resources != nullptr) {
            const TextureResHandle texHandle = resources->FindTextureHandleByKey(key);
            if (const auto *slot = resources->FindTextureReadOnly(texHandle);
                slot && slot->gpuImage.IsValid() &&
                slot->state != ResidencyState::EVICTING && slot->state != ResidencyState::FAILED) {
                Image::Descriptor desc{};
                desc.imageType   = slot->desc.imageType;
                desc.format      = slot->desc.format;
                desc.extent      = slot->desc.extent;
                desc.mipLevels   = slot->desc.mipLevels;
                desc.arrayLayers = slot->desc.arrayLayers;
                desc.samples     = slot->desc.samples;
                desc.usage       = slot->desc.usage;
                desc.memory      = slot->desc.memory;
                auto imported = ImportCachedSampledImage(slot->gpuImage, desc);
                if (const auto *handle = std::get_if<GraphImageHandle>(&imported)) {
                    resources->RecordTextureUse(texHandle, CurrentSyncPoint());
                    return *handle;
                }
            }
        }
        return std::nullopt;
    }

    void FrameComposer::AddOutput(FrameRenderTarget target, bool sampleable)
    {
        target.logicalToClip = ViewportMapping{target.output.extent, target.transform}.ClipTransform();
        target.logicalToClip.v[1] *= -1;
        target.logicalToClip.v[5] *= -1;
        scratch.outputs.push_back({target, sampleable});
    }

    const FrameBuildInputs &FrameComposer::GetInputs() const
    {
        return inputs;
    }

    std::optional<FrameRenderTarget> FrameComposer::GetOutput(ViewportId id) const
    {
        const auto found = std::find_if(scratch.outputs.begin(), scratch.outputs.end(),
                                        [&](const auto &output) { return output.target.output.viewport == id; });
        return found == scratch.outputs.end() ? std::optional<FrameRenderTarget>{} : found->target;
    }

    std::optional<GraphImageHandle> FrameComposer::ResolveViewOutput(ViewOutputRef ref) const
    {
        const auto found = std::find_if(scratch.outputs.begin(), scratch.outputs.end(), [&](const auto &output) {
            return output.sampleable && output.target.exportRequested && output.target.output.viewport == ref.viewport &&
                   output.target.revision == ref.revision;
        });
        if (found != scratch.outputs.end()) {
            return found->target.color;
        }
        return std::nullopt;
    }

    std::variant<FrameError, ShaderHandle> FrameComposer::CreateShader(const RenderTechniqueData &source)
    {
        auto created = CreateFrameShader(backend, source);
        if (const auto *handle = std::get_if<ShaderHandle>(&created); handle != nullptr && featureResources != nullptr) {
            featureResources->TrackShader(*handle);
        }
        return created;
    }

    FrameOperationResult FrameComposer::DestroyShader(ShaderHandle handle)
    {
        if (handle.IsValid() && featureResources != nullptr) {
            featureResources->UntrackShader(handle);
        }
        if (!handle.IsValid()) {
            return backend.DestroyShader(handle);
        }
        const RetireSet retire = backend.CaptureRetireSet();
        if (backend.IsRetired(retire)) {
            return backend.DestroyShader(handle);
        }
        if (!backend.GetShaderReflection(handle)) {
            return backend.DestroyShader(handle);
        }
        IRenderBackend *raw = &backend;
        backend.EnqueueRetire(retire, [raw, handle]() { (void)raw->DestroyShader(handle); });
        return FrameOperationComplete{};
    }

    std::shared_ptr<const ShaderReflection> FrameComposer::GetShaderReflection(ShaderHandle handle) const noexcept
    {
        return backend.GetShaderReflection(handle);
    }

    std::shared_ptr<const ShaderParameterTable> FrameComposer::GetShaderParameterTable(ShaderHandle handle) const noexcept
    {
        return backend.GetShaderParameterTable(handle);
    }

    std::variant<FrameError, SamplerHandle> FrameComposer::CreateSampler(const Sampler::Descriptor &desc)
    {
        auto &cache = externalSamplers ? *externalSamplers : localSamplers;
        return cache.Acquire(backend, desc);
    }

    std::optional<BackendSamplerDesc> FrameComposer::GetSamplerDesc(SamplerHandle handle) const noexcept
    {
        return backend.GetSamplerDesc(handle);
    }

    std::variant<FrameError, RasterBufferRange>
    FrameComposer::Upload(std::span<const std::byte> bytes, BufferUsageFlags usage, uint64_t requestedAlignment)
    {
        if (bytes.empty() || bytes.size() % 4 ||
            !(usage & (BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX | BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC)) ||
            requestedAlignment > 65536u)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Feature uploads require aligned vertex/index/storage/transfer bytes"};

        const uint64_t deviceStorageAlign = std::max<uint64_t>(4u, backend.GetCapabilities().minStorageBufferOffsetAlignment);
        const uint64_t baseAlign          = usage.TestBit(BufferUsageFlagBit::STORAGE) ? std::max<uint64_t>(64u, deviceStorageAlign) : 16u;
        uint64_t       align              = baseAlign;
        if (requestedAlignment > 1) {
            const uint64_t g = std::gcd(baseAlign, requestedAlignment);
            if (baseAlign / g > 65536u / requestedAlignment)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Feature upload alignment exceeds supported page alignment"};
            align = (baseAlign / g) * requestedAlignment;
        }
        const auto alignUp = [](uint64_t value, uint64_t step) -> std::optional<uint64_t> {
            if (step <= 1)
                return value;
            const uint64_t rem = value % step;
            if (!rem)
                return value;
            const uint64_t add = step - rem;
            if (value > UINT64_MAX - add)
                return {};
            return value + add;
        };

        constexpr uint64_t         kDefaultUploadPageSize = 512ull * 1024;
        constexpr uint64_t         kLargePageGranularity  = 64ull * 1024;
        constexpr BufferUsageFlags kUploadPageUsage       = BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX | BufferUsageFlagBit::STORAGE |
                                                            BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::TRANSFER_SRC;

        bool     reusePage        = false;
        uint64_t alignedGpuOffset = 0;
        if (activeUploadPage) {
            const auto aligned = alignUp(activeUploadPage->gpuOffset, align);
            if (aligned && *aligned <= activeUploadPage->capacity && bytes.size() <= activeUploadPage->capacity - *aligned) {
                reusePage        = true;
                alignedGpuOffset = *aligned;
            }
        }

        const bool canExtendTail =
            reusePage && builder.CanExtendTailBufferCopy(activeUploadPage->stagingBuffer, activeUploadPage->gpuBuffer,
                                                         activeUploadPage->lastStagingEnd, activeUploadPage->gpuOffset);
        uint64_t           coalescePad = 0;
        BackendUploadSlice slice{};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Frame upload requires an active IFrameContext"};
        if (canExtendTail && activeUploadPage->gpuOffset < alignedGpuOffset) {
            const uint64_t pad = alignedGpuOffset - activeUploadPage->gpuOffset;
            if (pad <= 4096) {
                auto combined = frameContext->AllocateFrameUpload(inputs.slot, pad + bytes.size(), 1u);
                if (const auto *s = std::get_if<BackendUploadSlice>(&combined)) {
                    if (!s->cpuPtr)
                        return FrameError{FrameErrorCode::INVALID_STATE, "Frame upload slice has no CPU mapping"};
                    std::memset(s->cpuPtr, 0, static_cast<size_t>(pad));
                    std::memcpy(s->cpuPtr + pad, bytes.data(), bytes.size());
                    if (s->buffer == activeUploadPage->stagingHandle && s->offset == activeUploadPage->lastStagingEnd) {
                        coalescePad  = pad;
                        slice        = *s;
                        slice.offset = s->offset + pad;
                        slice.size   = bytes.size();
                    } else {
                        slice        = *s;
                        slice.offset = s->offset + pad;
                        slice.size   = bytes.size();
                    }
                } else {
                    const auto &err = std::get<FrameError>(combined);
                    if (err.code != FrameErrorCode::OUT_OF_MEMORY)
                        return err;
                }
            }
        }
        if (!slice.buffer.IsValid()) {
            auto allocated = frameContext->AllocateFrameUpload(inputs.slot, bytes.size(), canExtendTail ? 1u : 4u);
            if (const auto *error = std::get_if<FrameError>(&allocated))
                return *error;
            slice = std::get<BackendUploadSlice>(allocated);
            if (!slice.cpuPtr)
                return FrameError{FrameErrorCode::INVALID_STATE, "Frame upload slice has no CPU mapping"};
            std::memcpy(slice.cpuPtr, bytes.data(), bytes.size());
        }

        const auto stagingDesc = backend.GetBufferDesc(slice.buffer);
        if (!stagingDesc)
            return FrameError{FrameErrorCode::INVALID_STATE, "Frame upload slice buffer metadata unavailable"};
        auto staging = builder.Import(slice.buffer, stagingDesc->size, stagingDesc->usage, CopyBufferState::HOST_WRITE,
                                      CopyBufferState::HOST_WRITE, true);
        if (const auto *error = std::get_if<FrameError>(&staging))
            return *error;
        const auto stagingHandle = std::get<GraphBufferHandle>(staging);

        if (!reusePage) {
            uint64_t pageSize = kDefaultUploadPageSize;
            if (bytes.size() > pageSize) {
                const auto rounded = alignUp(bytes.size(), kLargePageGranularity);
                if (!rounded)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Feature upload page size overflow"};
                pageSize = *rounded;
            }
            Buffer::Descriptor desc;
            desc.size   = pageSize;
            desc.usage  = kUploadPageUsage;
            desc.memory = MemoryType::GPU_ONLY;
            auto target = builder.CreateTransient(desc);
            if (const auto *error = std::get_if<FrameError>(&target))
                return *error;
            const auto handle = std::get<GraphBufferHandle>(target);
            auto       copied = builder.Copy(BufferCopyPass{stagingHandle, handle, slice.offset, 0, slice.size});
            if (const auto *error = std::get_if<FrameError>(&copied))
                return *error;
            ++uploadPagesCount;
            ++uploadCopyCount;
            uploadBytesTotal += bytes.size();
            const uint64_t newRemaining = pageSize - slice.size;
            const uint64_t oldRemaining = activeUploadPage ? (activeUploadPage->capacity - activeUploadPage->gpuOffset) : 0;
            if (!activeUploadPage || newRemaining >= oldRemaining)
                activeUploadPage = UploadPage{handle, stagingHandle, slice.buffer, pageSize, slice.size, slice.offset + slice.size};
            return RasterBufferRange{handle, 0, slice.size};
        }

        const bool coalesced = canExtendTail && stagingHandle == activeUploadPage->stagingBuffer &&
                               slice.offset == activeUploadPage->lastStagingEnd + coalescePad &&
                               builder.TryExtendTailBufferCopy(activeUploadPage->stagingBuffer, activeUploadPage->gpuBuffer,
                                                               activeUploadPage->lastStagingEnd, activeUploadPage->gpuOffset,
                                                               coalescePad + slice.size);
        if (!coalesced) {
            auto copied = builder.Copy(BufferCopyPass{stagingHandle, activeUploadPage->gpuBuffer, slice.offset, alignedGpuOffset, slice.size});
            if (const auto *error = std::get_if<FrameError>(&copied))
                return *error;
            ++uploadCopyCount;
        }
        uploadBytesTotal += bytes.size();
        activeUploadPage->stagingBuffer  = stagingHandle;
        activeUploadPage->stagingHandle  = slice.buffer;
        activeUploadPage->gpuOffset      = alignedGpuOffset + slice.size;
        activeUploadPage->lastStagingEnd = slice.offset + slice.size;
        return RasterBufferRange{activeUploadPage->gpuBuffer, alignedGpuOffset, slice.size};
    }

    std::variant<FrameError, RasterUniformBinding>
    FrameComposer::WriteUniform(uint32_t set, uint32_t binding, std::span<const std::byte> bytes, ShaderResourceType type)
    {
        if (set >= MAX_SHADER_SETS || binding >= 32 ||
            (type != ShaderResourceType::UNIFORM_BUFFER && type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Uniform allocation requires an explicit uniform binding type"};
        if (!inputs.slot.IsValid())
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Uniform write requires an active frame slot"};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Uniform write requires an active IFrameContext"};
        if (const auto probe = frameContext->AllocateFrameUpload(inputs.slot, 0, 1); const auto *err = std::get_if<FrameError>(&probe)) {
            if (err->code != FrameErrorCode::INVALID_ARGUMENT)
                return *err;
        }
        const uint64_t uploadHash = FrameComposerScratch::UniformUploadView::ComputeHash(set, binding, type, bytes);
        if (const auto found = scratch.uniformUploads.find(FrameComposerScratch::UniformUploadView{set, binding, type, bytes, uploadHash});
            found != scratch.uniformUploads.end())
            return found->second;
        if (bytes.empty())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Uniform upload is empty"};
        const uint64_t align     = std::max<uint64_t>(1u, backend.GetCapabilities().minUniformBufferOffsetAlignment);
        auto           allocated = frameContext->AllocateFrameUpload(inputs.slot, bytes.size(), align);
        if (const auto *error = std::get_if<FrameError>(&allocated))
            return *error;
        const auto &slice = std::get<BackendUploadSlice>(allocated);
        if (!slice.cpuPtr)
            return FrameError{FrameErrorCode::INVALID_STATE, "Uniform upload slice has no CPU mapping"};
        std::memcpy(slice.cpuPtr, bytes.data(), bytes.size());
        const bool dynamic = type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
        if (dynamic && slice.offset > UINT32_MAX)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Uniform offset exceeds the dynamic offset range"};
        GraphBufferHandle bufferHandle{};
        if (slice.buffer == lastUniformBuffer && lastUniformBufferHandle.graph != 0) {
            bufferHandle = lastUniformBufferHandle;
        } else {
            const auto sliceDesc = backend.GetBufferDesc(slice.buffer);
            if (!sliceDesc)
                return FrameError{FrameErrorCode::INVALID_STATE, "Uniform upload buffer metadata unavailable"};
            auto imported = builder.Import(slice.buffer, sliceDesc->size, sliceDesc->usage, CopyBufferState::HOST_WRITE,
                                           CopyBufferState::HOST_WRITE, true);
            if (const auto *error = std::get_if<FrameError>(&imported))
                return *error;
            bufferHandle            = std::get<GraphBufferHandle>(imported);
            lastUniformBuffer       = slice.buffer;
            lastUniformBufferHandle = bufferHandle;
        }
        RasterUniformBinding result{set,
                                    binding,
                                    {bufferHandle, dynamic ? 0 : slice.offset, bytes.size()},
                                    dynamic ? static_cast<uint32_t>(slice.offset) : 0};
        if (scratch.uniformUploads.size() < 1024)
            scratch.uniformUploads.emplace(FrameComposerScratch::UniformUploadKey{set, binding, type, bytes, uploadHash}, result);
        return result;
    }

    std::variant<FrameError, FrameBindingGroupUse>
    FrameComposer::MaterializeParameters(ShaderHandle shader, uint32_t set, const ShaderParameterTransactionState &state, RasterBindingDraft resources)
    {
        if (!shader.IsValid() || set >= MAX_SHADER_SETS)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid parameter group shader/set"};
        if (!inputs.slot.IsValid())
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "MaterializeParameters requires an active frame slot"};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "MaterializeParameters requires an active IFrameContext"};
        if (const auto probe = frameContext->AllocateFrameUpload(inputs.slot, 0, 1); const auto *err = std::get_if<FrameError>(&probe)) {
            if (err->code != FrameErrorCode::INVALID_ARGUMENT)
                return *err;
        }
        const auto reflection = backend.GetShaderReflection(shader);
        const auto parameters = backend.GetShaderParameterTable(shader);
        if (!reflection || !parameters)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader reflection or parameter table is unavailable"};
        if (auto error = ValidateParameterResources(shader, *reflection, *parameters, set, state, resources, nullptr))
            return *error;
        ShaderParameterTransaction                   update(*reflection, *parameters, set, state);
        std::shared_ptr<const ShaderParameterPacket> packet;
        if (!update.Finalize(packet))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, update.GetError()};
        for (const auto &uniform : packet->uniforms) {
            const auto allocated = WriteUniform(set, uniform.binding, uniform.bytes, uniform.type);
            if (const auto *error = std::get_if<FrameError>(&allocated))
                return *error;
            resources.uniforms.push_back(std::get<RasterUniformBinding>(allocated));
        }
        RasterDraw staged;
        staged.shader          = shader;
        const auto stagedBound = SetRasterBindings(staged, *reflection, std::move(resources));
        if (const auto *error = std::get_if<FrameError>(&stagedBound))
            return *error;
        auto result = std::move(staged.groups[set]);
        if (result.group) {
            if (const auto found = scratch.internedGroups.find(result.group); found != scratch.internedGroups.end())
                result.group = found->second;
            else if (scratch.internedGroups.size() < 2048)
                scratch.internedGroups.emplace(result.group, result.group);
        }
        return result;
    }

    std::variant<FrameError, FrameBindingGroupUse>
    FrameComposer::InternBindingGroup(ShaderHandle shader, uint32_t set, RasterBindingDraft resources)
    {
        if (!shader.IsValid() || set >= MAX_SHADER_SETS)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid binding group shader/set"};
        auto built = FrameGraphServices::InternBindingGroup(shader, set, std::move(resources));
        if (const auto *error = std::get_if<FrameError>(&built))
            return *error;
        auto &result = std::get<FrameBindingGroupUse>(built);
        if (result.group) {
            if (const auto found = scratch.internedGroups.find(result.group); found != scratch.internedGroups.end())
                result.group = found->second;
            else if (scratch.internedGroups.size() < 2048)
                scratch.internedGroups.emplace(result.group, result.group);
        }
        return std::move(result);
    }

    uint64_t FrameComposer::GetGraphId() const noexcept
    {
        return builder.GetId();
    }

    std::variant<FrameError, GraphBufferHandle>
    FrameComposer::ImportCachedBuffer(BufferHandle handle, CopyBufferState initial, CopyBufferState final)
    {
        if (const auto existing = builder.FindImportedBuffer(handle)) {
            return *existing;
        }
        const auto desc = backend.GetBufferDesc(handle);
        if (!desc) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer handle is unknown or destroyed"};
        }
        return builder.Import(handle, desc->size, desc->usage, initial, final, true);
    }

    std::variant<FrameError, GraphImageHandle>
    FrameComposer::ImportCachedSampledImage(ImageHandle handle, const Image::Descriptor &desc, ImageLayout layout) const
    {
        if (const auto existing = builder.FindImportedImage(handle)) {
            return *existing;
        }
        FrameGraphImage img{};
        img.image       = handle;
        img.descriptor  = desc;
        img.initial     = layout;
        img.final       = layout;
        img.initialized = true;
        return builder.Import(std::move(img));
    }

    std::optional<uint16_t> FrameComposer::ResolveMeshVertexMask(MeshResHandle meshHandle, bool instanced) const noexcept
    {
        if (!resources || !meshHandle.IsValid()) {
            return std::nullopt;
        }
        const auto *slot = resources->FindMeshReadOnly(meshHandle);
        if (!slot || !slot->vertexBuffer.IsValid()) {
            return std::nullopt;
        }
        VertexSemanticMask mask = RenderVertexMask(slot->renderMeshData.streams, slot->renderMeshData.attributes);
        if (instanced) {
            mask.Set(VertexSemantic::INSTANCE);
        }
        return mask.mask;
    }

    std::variant<FrameError, ResolvedMaterialBinding> FrameComposer::ResolveMaterialBinding(MaterialInstanceResHandle instanceHandle,
                                                                                            Name                      tag,
                                                                                            uint16_t                  vertexMask,
                                                                                            bool                      skinned,
                                                                                            const ShaderVariant      *pipelineValues)
    {
        if (!resources) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceManager unavailable for material resolution"};
        }
        if (tag.Empty() || !instanceHandle.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material binding resolution requires a tag and valid instance handle"};
        }
        const auto *inst = resources->FindMaterialInstanceReadOnly(instanceHandle);
        if (!inst || inst->state == ResidencyState::EVICTING) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material instance handle is missing or evicting"};
        }
        const auto *tpl = resources->FindMaterialTemplateReadOnly(inst->templateHandle);
        if (!tpl) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Material template handle is missing"};
        }

        const bool hasTagVariants =
            std::ranges::any_of(tpl->variants, [&](const MaterialVariantShaderEntry &v) { return v.tag == tag; });

        ShaderHandle                            shader;
        MaterialRenderState                     renderState = tpl->opaqueRenderState;
        std::shared_ptr<const ShaderReflection> reflection;

        if (!hasTagVariants) {
            if (tpl->variants.empty() && tpl->placeholderShader.IsValid() && tag == Name("opaque")) {
                shader     = tpl->placeholderShader;
                reflection = backend.GetShaderReflection(shader);
            } else {
                // Material has no technique for this pass queue tag; return empty binding so caller skips cleanly.
                return ResolvedMaterialBinding{};
            }
        } else {
            const ShaderVariant               empty;
            const MaterialVariantShaderEntry *variant =
                resources->ResolveMaterialVariant(instanceHandle, tag, vertexMask, skinned, pipelineValues ? *pipelineValues : empty);
            if (variant && variant->shader.IsValid()) {
                shader      = variant->shader;
                renderState = variant->renderState;
                reflection  = variant->reflection ? variant->reflection : backend.GetShaderReflection(shader);
            } else if (tpl->placeholderShader.IsValid()) {
                shader     = tpl->placeholderShader;
                reflection = backend.GetShaderReflection(shader);
            } else {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Draw requires its exact material variant for this Pass/View"};
            }
        }

        if (!shader.IsValid() || !reflection) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Resolved material shader is unavailable on this backend"};
        }
        if (const auto reg = builder.RegisterShaderMetadata(shader, reflection); std::holds_alternative<FrameError>(reg)) {
            return std::get<FrameError>(reg);
        }

        ResolvedMaterialBinding out;
        out.shader          = shader;
        out.renderState     = renderState;
        out.instanceVersion = inst->bindingVersion;
        out.templateVersion = tpl->bindingVersion;
        out.usesBindless    = tpl->usesBindless;
        out.surfaceFacts    = inst->surfaceFacts;
        out.uniformBinding  = tpl->schema.set2Layout.uniformBinding;

        if (inst->paramSlice.IsValid() && !inst->params.uniformBytes.empty()) {
            auto importedBuf = ImportCachedBuffer(inst->paramSlice.buffer, CopyBufferState::HOST_WRITE, CopyBufferState::SHADER_READ);
            if (const auto *error = std::get_if<FrameError>(&importedBuf)) {
                return *error;
            }
            out.paramBuffer = std::get<GraphBufferHandle>(importedBuf);
            out.paramOffset = inst->paramSlice.offset;
            out.paramSize   = static_cast<uint32_t>(inst->params.uniformBytes.size());
        }

        uint64_t texHash = 14695981039346656037ull;
        const auto mixHash = [&](uint64_t v) {
            texHash ^= v;
            texHash *= 1099511628211ull;
        };

        const SyncPoint frameSync = CurrentSyncPoint();
        out.textures.reserve(inst->params.textures.size());
        const auto isSampleableTex = [](const TextureResourceSlot *slot) noexcept {
            return slot != nullptr && slot->gpuImage.IsValid() && slot->state == ResidencyState::RESIDENT;
        };
        for (const auto &tb : inst->params.textures) {
            TextureResHandle           texHandle = tb.texture;
            const TextureResourceSlot *texSlot   = texHandle.IsValid() ? resources->FindTextureReadOnly(texHandle) : nullptr;
            // Fall back to assetKey lookup whenever cached handle is invalid or stale after release-and-recreate.
            if (!isSampleableTex(texSlot)) {
                if (const auto it = inst->textureKeyBindings.find(tb.binding); it != inst->textureKeyBindings.end()) {
                    const TextureResHandle rebound = resources->FindTextureHandleByKey(it->second);
                    if (const auto *reboundSlot = rebound.IsValid() ? resources->FindTextureReadOnly(rebound) : nullptr;
                        isSampleableTex(reboundSlot)) {
                        texHandle = rebound;
                        texSlot   = reboundSlot;
                    }
                }
            }
            ImageHandle       imgHandle;
            Image::Descriptor imgDesc{};
            uint64_t          ver        = 0u;
            bool              usedLive   = false;
            if (isSampleableTex(texSlot)) {
                imgHandle           = texSlot->gpuImage;
                imgDesc.imageType   = texSlot->desc.imageType;
                imgDesc.format      = texSlot->desc.format;
                imgDesc.extent      = texSlot->desc.extent;
                imgDesc.mipLevels   = texSlot->desc.mipLevels;
                imgDesc.arrayLayers = texSlot->desc.arrayLayers;
                imgDesc.samples     = texSlot->desc.samples;
                imgDesc.usage       = texSlot->desc.usage;
                imgDesc.memory      = texSlot->desc.memory;
                ver                 = texSlot->bindingVersion;
                usedLive            = true;
            } else {
                imgHandle           = resources->GetFallbackTexture(tb.fallback);
                imgDesc.imageType   = ImageType::IMAGE_2D;
                imgDesc.format      = PixelFormat::RGBA8_UNORM;
                imgDesc.extent      = {1u, 1u, 1u};
                imgDesc.mipLevels   = 1u;
                imgDesc.arrayLayers = 1u;
                imgDesc.samples     = SampleCount::X1;
                imgDesc.usage       = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                imgDesc.memory      = MemoryType::GPU_ONLY;
            }
            auto importedImg = ImportCachedSampledImage(imgHandle, imgDesc);
            if (const auto *error = std::get_if<FrameError>(&importedImg)) {
                return *error;
            }
            if (usedLive) {
                resources->RecordTextureUse(texHandle, frameSync);
            }
            out.textures.emplace_back(tb.binding, std::get<GraphImageHandle>(importedImg));
            mixHash(tb.binding);
            mixHash(imgHandle.index);
            mixHash(imgHandle.generation);
            mixHash(ver);
        }
        out.textureVersionHash = texHash;

        out.samplers.reserve(inst->params.samplers.size());
        for (const auto &sb : inst->params.samplers) {
            if (!sb.sampler.IsValid()) {
                continue;
            }
            if (auto err = RegisterSamplerMeta(sb.sampler)) {
                return *err;
            }
            out.samplers.emplace_back(sb.binding, sb.sampler);
        }

        resources->RecordMaterialInstanceUse(instanceHandle, frameSync);
        return out;
    }

    std::variant<FrameError, ResolvedMeshDraw> FrameComposer::ResolveMeshDraw(MeshResHandle meshHandle,
                                                                              uint32_t      lodIndex,
                                                                              uint32_t      subMeshIndex,
                                                                              ShaderHandle  shader,
                                                                              uint32_t      instanceCount)
    {
        if (!resources) {
            return FrameError{FrameErrorCode::INVALID_STATE, "RenderResourceManager unavailable for mesh draw resolution"};
        }
        const auto *slot = resources->FindMeshReadOnly(meshHandle);
        if (!slot || !slot->vertexBuffer.IsValid() || lodIndex >= slot->renderMeshData.lods.size()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Draw requires a resident mesh and valid LOD"};
        }
        auto matchedAttrs = resources->ResolveCachedVertexInputs(meshHandle, shader);
        if (const auto *error = std::get_if<FrameError>(&matchedAttrs)) {
            return *error;
        }
        const auto &attrs = std::get<std::span<const RasterVertexAttribute>>(matchedAttrs);

        const auto         vbDesc = backend.GetBufferDesc(slot->vertexBuffer);
        const BufferHandle ibBuf  = slot->indexBuffer.IsValid() ? slot->indexBuffer : slot->vertexBuffer;
        const auto         ibDesc = backend.GetBufferDesc(ibBuf);
        if (!vbDesc || !ibDesc) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Mesh buffer backing is unavailable on this backend"};
        }

        const auto validRange = [](uint64_t total, uint64_t offset, uint64_t range) {
            return range != 0u && offset <= total && range <= total - offset;
        };
        for (const auto &stream : slot->renderMeshData.streams) {
            if (!stream.stride || stream.size < stream.stride ||
                !validRange(vbDesc->size, slot->vertexBufferOffset + stream.offset, stream.size)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared vertex stream exceeds its backing"};
            }
        }

        const auto    &lod         = slot->renderMeshData.lods[lodIndex];
        const uint64_t indexOffset = slot->indexBuffer.IsValid() ? slot->indexBufferOffset : 0u;
        if ((lod.sections.empty() && subMeshIndex != 0u) || (!lod.sections.empty() && subMeshIndex >= lod.sections.size())) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Draw requires a valid mesh section"};
        }
        if (!validRange(ibDesc->size, indexOffset + lod.offset, lod.size)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared index range exceeds its backing"};
        }
        auto           cmd       = lod.sections.empty() ? lod.command : lod.sections[subMeshIndex];
        const uint64_t indexSize = lod.type == IndexType::U16 ? 2u : 4u;
        if ((lod.type != IndexType::U16 && lod.type != IndexType::U32) || ((indexOffset + lod.offset) % indexSize) != 0u ||
            !cmd.indexCount || !cmd.instanceCount || static_cast<uint64_t>(cmd.firstIndex) + cmd.indexCount > lod.size / indexSize) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Prepared mesh section exceeds its index range"};
        }
        if (instanceCount > 0u) {
            cmd.instanceCount = instanceCount;
            cmd.firstInstance = 0u;
        }

        auto vbGraph = ImportCachedBuffer(slot->vertexBuffer, CopyBufferState::COMMON, CopyBufferState::COMMON);
        if (const auto *error = std::get_if<FrameError>(&vbGraph)) {
            return *error;
        }
        auto ibGraph = (ibBuf == slot->vertexBuffer) ? vbGraph : ImportCachedBuffer(ibBuf, CopyBufferState::COMMON, CopyBufferState::COMMON);
        if (const auto *error = std::get_if<FrameError>(&ibGraph)) {
            return *error;
        }

        ResolvedMeshDraw out;
        out.attributes.assign(attrs.begin(), attrs.end());
        out.vertices.reserve(slot->renderMeshData.streams.size());
        const GraphBufferHandle vbHandle = std::get<GraphBufferHandle>(vbGraph);
        const GraphBufferHandle ibHandle = std::get<GraphBufferHandle>(ibGraph);
        for (const auto &stream : slot->renderMeshData.streams) {
            out.vertices.push_back(RasterVertexStream{{vbHandle, slot->vertexBufferOffset + stream.offset, stream.size}, stream.stride, stream.rate});
        }
        out.indexed    = RasterIndexedDraw{{ibHandle, indexOffset + lod.offset, lod.size}, lod.type, cmd};
        out.vertexMask = RenderVertexMask(slot->renderMeshData.streams, slot->renderMeshData.attributes).mask;
        resources->RecordMeshUse(meshHandle, CurrentSyncPoint());
        return out;
    }

    std::variant<FrameError, GraphBufferHandle> FrameComposer::CreateBuffer(const Buffer::Descriptor &desc)
    {
        return builder.CreateTransient(desc);
    }

    std::variant<FrameError, GraphBufferHandle>
    FrameComposer::ImportBuffer(BufferHandle buffer, CopyBufferState initial, CopyBufferState final, bool initialized)
    {
        if (!buffer.IsValid())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Imported feature buffer handle is invalid"};
        const auto desc = backend.GetBufferDesc(buffer);
        if (!desc)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Imported feature buffer is unknown or destroyed"};
        return builder.Import(buffer, desc->size, desc->usage, initial, final, initialized);
    }

    std::variant<FrameError, GraphImageHandle> FrameComposer::CreateImage(const Image::Descriptor &desc)
    {
        return builder.CreateTransient(desc);
    }

    BackendCapabilities FrameComposer::GetBackendCapabilities() const noexcept
    {
        return backend.GetCapabilities();
    }

    std::optional<Image::Descriptor> FrameComposer::GetImageDescriptor(GraphImageHandle image) const noexcept
    {
        return builder.GetImageDescriptor(image);
    }

    bool FrameComposer::IsTransientImage(GraphImageHandle image) const noexcept
    {
        return builder.IsTransientImage(image);
    }

    std::variant<FrameError, FramePersistentImage> FrameComposer::CreatePersistentImage(const Image::Descriptor &desc)
    {
        if (!desc.extent.width || !desc.extent.height || !desc.extent.depth || !desc.mipLevels || !desc.arrayLayers ||
            desc.format == PixelFormat::UNDEFINED || !desc.usage.TestBit(ImageUsageFlagBit::SAMPLED))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent image requires valid sampled storage"};
        if (desc.memory != MemoryType::GPU_ONLY || desc.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent image requires non-transient device storage"};
        BackendImageDesc bdesc{};
        bdesc.imageType   = desc.imageType;
        bdesc.format      = desc.format;
        bdesc.extent      = desc.extent;
        bdesc.mipLevels   = desc.mipLevels;
        bdesc.arrayLayers = desc.arrayLayers;
        bdesc.samples     = desc.samples;
        bdesc.usage       = desc.usage;
        bdesc.viewUsage   = desc.viewUsage;
        bdesc.memory      = desc.memory;
        auto created      = backend.CreateImage(bdesc);
        if (const auto *error = std::get_if<FrameError>(&created))
            return *error;
        const auto handle  = std::get<ImageHandle>(created);
        if (frameContext == nullptr) {
            (void)backend.DestroyImage(handle);
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent image tracking requires an active IFrameContext"};
        }
        const auto tracked = frameContext->TrackImage(handle, ImageLayout::UNDEFINED);
        if (const auto *error = std::get_if<FrameError>(&tracked)) {
            (void)backend.DestroyImage(handle);
            return *error;
        }
        return FramePersistentImage{handle, desc, MakeOwnedImageToken(anchor, handle), std::make_shared<uint8_t>(0),
                                    &backend, frameContext, anchor};
    }

    std::variant<FrameError, FrameImportedImage> FrameComposer::ImportPersistentImage(const FramePersistentImage &persistent, ImageLayout finalLayout)
    {
        if (const auto error = ValidateImageBoundaryState(ImageBoundaryState{finalLayout}, 1, true))
            return *error;
        if (!persistent.image.IsValid())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent image handle is invalid"};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent image import requires an active IFrameContext"};
        const bool sameOwner = persistent.ownerContext == frameContext &&
                               (anchor ? (persistent.ownerAnchor.lock() == anchor)
                                       : (persistent.ownerAnchor.expired() && persistent.ownerBackend == &backend));
        if (!sameOwner)
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Persistent image belongs to a different backend or frame context"};
        const auto tracked = frameContext->GetImageState(persistent.image);
        if (const auto *error = std::get_if<FrameError>(&tracked))
            return *error;
        const auto &snap = std::get<TrackedImageStateSnapshot>(tracked);
        if (!snap.acceptedContents)
            return FrameError{FrameErrorCode::INVALID_STATE, "Persistent image has no tracked content state"};
        FrameGraphImage image{};
        image.image               = persistent.image;
        image.descriptor          = persistent.descriptor;
        image.initial             = snap.accepted;
        image.final               = finalLayout;
        image.initializedContents = snap.acceptedContents;
        const auto contents       = ResolveInitializedImageContents(image);
        if (const auto *error = std::get_if<FrameError>(&contents))
            return *error;
        const auto &resolved = std::get<ResolvedImageContents>(contents);
        const bool  initialized =
            resolved.ranges.size() == 1 && resolved.ranges.front().begin == 0 && resolved.ranges.front().end == resolved.subresourceOffsets.back();
        const auto imported = builder.Import(std::move(image));
        if (const auto *error = std::get_if<FrameError>(&imported))
            return *error;
        if (persistent.borrowerPin) {
            if (const auto kept = builder.KeepAlive(persistent.borrowerPin); std::holds_alternative<FrameError>(kept))
                return std::get<FrameError>(kept);
        }
        if (persistent.owner) {
            if (const auto kept = builder.KeepAlive(persistent.owner); std::holds_alternative<FrameError>(kept))
                return std::get<FrameError>(kept);
        }
        return FrameImportedImage{std::get<GraphImageHandle>(imported), initialized};
    }

    std::variant<FrameError, FramePersistentBuffer> FrameComposer::CreatePersistentBuffer(const Buffer::Descriptor &desc)
    {
        if (desc.size == 0u || !desc.usage)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent buffer requires nonzero size and usage"};
        if (desc.memory != MemoryType::GPU_ONLY)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent buffer requires device-local storage"};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent buffer tracking requires an active IFrameContext"};
        BackendBufferDesc bdesc{};
        bdesc.size   = desc.size;
        bdesc.usage  = desc.usage;
        bdesc.memory = desc.memory;
#if SKY_ENABLE_RESOURCE_NAME
        bdesc.debugName = (desc.name != nullptr && *desc.name != '\0') ? desc.name : nullptr;
#endif
        auto created = backend.CreateBuffer(bdesc);
        if (const auto *error = std::get_if<FrameError>(&created))
            return *error;
        const auto handle  = std::get<BufferHandle>(created);
        const auto tracked = frameContext->TrackBuffer(handle, CopyBufferState::COMMON);
        if (const auto *error = std::get_if<FrameError>(&tracked)) {
            (void)backend.DestroyBuffer(handle);
            return *error;
        }
        std::function<bool()> claimRetire;
        if (featureResources != nullptr) {
            featureResources->TrackBuffer(handle);
            FeatureResourceTracker *tracker = featureResources;
            claimRetire                     = [tracker, handle]() { return tracker->UntrackBuffer(handle); };
        }
        return FramePersistentBuffer{handle, desc, MakeOwnedBufferToken(anchor, handle, std::move(claimRetire)), std::make_shared<uint8_t>(0),
                                     &backend, frameContext, anchor};
    }

    std::variant<FrameError, FrameImportedBuffer> FrameComposer::ImportPersistentBuffer(const FramePersistentBuffer &persistent,
                                                                                        CopyBufferState              finalState)
    {
        if (!IsValidFrameBufferState(finalState))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent buffer final state is invalid"};
        if (!persistent.buffer.IsValid())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Persistent buffer handle is invalid"};
        if (frameContext == nullptr)
            return FrameError{FrameErrorCode::UNSUPPORTED, "Persistent buffer import requires an active IFrameContext"};
        const bool sameOwner = persistent.ownerContext == frameContext &&
                               (anchor ? (persistent.ownerAnchor.lock() == anchor)
                                       : (persistent.ownerAnchor.expired() && persistent.ownerBackend == &backend));
        if (!sameOwner)
            return FrameError{FrameErrorCode::WRONG_CONTEXT, "Persistent buffer belongs to a different backend or frame context"};
        const auto tracked = frameContext->GetBufferState(persistent.buffer);
        if (const auto *error = std::get_if<FrameError>(&tracked))
            return *error;
        const auto &snap        = std::get<TrackedBufferStateSnapshot>(tracked);
        const bool  initialized = snap.acceptedSerial != 0u;
        const auto  imported =
            builder.Import(persistent.buffer, persistent.descriptor.size, persistent.descriptor.usage, snap.accepted, finalState, initialized);
        if (const auto *error = std::get_if<FrameError>(&imported))
            return *error;
        if (persistent.borrowerPin) {
            if (const auto kept = builder.KeepAlive(persistent.borrowerPin); std::holds_alternative<FrameError>(kept))
                return std::get<FrameError>(kept);
        }
        if (persistent.owner) {
            if (const auto kept = builder.KeepAlive(persistent.owner); std::holds_alternative<FrameError>(kept))
                return std::get<FrameError>(kept);
        }
        return FrameImportedBuffer{std::get<GraphBufferHandle>(imported), initialized};
    }

    FrameOperationResult FrameComposer::Copy(BufferCopyPass pass)
    {
        return builder.Copy(pass);
    }

    FrameOperationResult FrameComposer::Copy(BufferImageCopyPass pass)
    {
        return builder.Copy(pass);
    }

    FrameOperationResult FrameComposer::Raster(FrameRasterPass pass)
    {
        for (const auto &draw : pass.draws) {
            if (auto err = RegisterShaderMeta(draw.shader))
                return *err;
            if (auto err = RegisterGroupsMeta(draw.groups))
                return *err;
        }
        return builder.Raster(std::move(pass));
    }

    FrameOperationResult FrameComposer::Compute(FrameComputePass pass)
    {
        if (auto err = RegisterShaderMeta(pass.shader))
            return *err;
        if (auto err = RegisterGroupsMeta(pass.groups))
            return *err;
        return builder.Compute(std::move(pass));
    }

    FrameOperationResult FrameComposer::ClearImage(ClearImagePass pass)
    {
        return builder.ClearImage(std::move(pass));
    }

    FrameOperationResult FrameComposer::Export(GraphBufferExport value)
    {
        return builder.Export(value);
    }

    FrameOperationResult FrameComposer::Export(GraphImageHandle value)
    {
        const auto result = builder.Export(value);
        if (std::holds_alternative<FrameOperationComplete>(result))
            for (auto &output : scratch.outputs)
                if (output.target.color == value)
                    output.target.exportRequested = true;
        return result;
    }
} // namespace sky::aurora
