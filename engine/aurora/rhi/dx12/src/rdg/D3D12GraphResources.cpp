#include "D3D12GraphInternal.h"

#include "D3D12BindlessTable.h"
#include <D3D12Sampler.h>
#include <algorithm>
#include <aurora/rdg/FrameBindingLookup.h>
#include <common/BindingGroupCache.h>
#include <common/RenderPassPlanner.h>
#include <core/template/SmallVector.h>
#include <mutex>
#include <rdg/D3D12RenderBackend.h>

namespace sky::aurora::d3d12_rdg {
    namespace {
        enum class ResolvedDescKind : uint8_t {
            SRV_IMAGE = 0,
            UAV_IMAGE,
            CBV_BUFFER,
            STORAGE_BUFFER,
            END,
        };

        struct ResolvedDescWrite {
            ResolvedDescKind      kind     = ResolvedDescKind::END;
            D3D12Image           *image    = nullptr;
            RasterImageView       imageView{};
            D3D12Buffer          *buffer   = nullptr;
            uint64_t              offset   = 0;
            uint64_t              range    = 0;
            const ShaderResource *resource = nullptr;
        };

        void WriteD3D12DescriptorTable(D3D12Device                       &device,
                                       std::span<const ResolvedDescWrite> writes,
                                       D3D12_CPU_DESCRIPTOR_HANDLE        dst) noexcept
        {
            auto      *native = device.GetNativeHandle();
            const UINT inc    = native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            for (const auto &w : writes) {
                if (w.kind == ResolvedDescKind::SRV_IMAGE) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    srv.Format =
                        w.image->GetPixelFormat() == PixelFormat::D32 ? DXGI_FORMAT_R32_FLOAT : FromPixelFormat(w.image->GetPixelFormat());
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    if (w.imageView.type == ImageViewType::VIEW_2D_ARRAY) {
                        srv.ViewDimension                  = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                        srv.Texture2DArray.MostDetailedMip = w.imageView.baseMip;
                        srv.Texture2DArray.MipLevels       = w.imageView.mipCount;
                        srv.Texture2DArray.FirstArraySlice = w.imageView.baseLayer;
                        srv.Texture2DArray.ArraySize       = w.imageView.layerCount;
                    } else {
                        srv.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
                        srv.Texture2D.MostDetailedMip = w.imageView.baseMip;
                        srv.Texture2D.MipLevels       = w.imageView.mipCount;
                    }
                    native->CreateShaderResourceView(w.image->GetNativeHandle(), &srv, dst);
                } else if (w.kind == ResolvedDescKind::UAV_IMAGE) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                    uav.Format = FromPixelFormat(w.image->GetPixelFormat());
                    if (w.imageView.type == ImageViewType::VIEW_2D_ARRAY) {
                        uav.ViewDimension                  = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                        uav.Texture2DArray.MipSlice        = w.imageView.baseMip;
                        uav.Texture2DArray.FirstArraySlice = w.imageView.baseLayer;
                        uav.Texture2DArray.ArraySize       = w.imageView.layerCount;
                    } else {
                        uav.ViewDimension      = D3D12_UAV_DIMENSION_TEXTURE2D;
                        uav.Texture2D.MipSlice = w.imageView.baseMip;
                    }
                    native->CreateUnorderedAccessView(w.image->GetNativeHandle(), nullptr, &uav, dst);
                } else if (w.kind == ResolvedDescKind::CBV_BUFFER) {
                    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{
                        w.buffer->GetNativeHandle()->GetGPUVirtualAddress() + w.offset, static_cast<UINT>(w.range)};
                    native->CreateConstantBufferView(&cbv, dst);
                } else if (w.kind == ResolvedDescKind::STORAGE_BUFFER) {
                    (void)w.buffer->CreateStorageView(dst, *w.resource, w.offset, w.range);
                }
                dst.ptr += inc;
            }
        }
    } // namespace

    std::variant<FrameError, D3D12ResolvedBindings> ResolveD3D12Bindings(D3D12Device                     &device,
                                                                         D3D12FrameContext               &context,
                                                                         BackendFrameSlot                 slot,
                                                                         const FrameGraphData            &data,
                                                                         const FrameResourceBindings     &frameBindings,
                                                                         const ResolvedFrameGraphHandles &resolved,
                                                                         D3D12Shader                     *shader,
                                                                         const FrameBindingGroups        &groups,
                                                                         std::span<D3D12Buffer *const>    buffers,
                                                                         std::span<D3D12Image *const>     images,
                                                                         D3D12FrameEncoder               &encoder,
                                                                         D3D12BindingCache               &cache,
                                                                         std::vector<D3D12_SAMPLER_DESC> &samplerScratch,
                                                                         uint64_t                        &bgHits,
                                                                         uint64_t                        &bgMisses)
    {
        FrameComputePass proxy;
        proxy.groups                                                = groups;
        const auto                                     passBindings = ResolveComputeBindings(proxy);
        const FrameBindingLookup<FrameBufferBinding>   buffersLookup(passBindings.buffers);
        const FrameBindingLookup<FrameImageBinding>    imagesLookup(passBindings.images);
        const FrameBindingLookup<RasterSamplerBinding> samplersLookup(passBindings.samplers);
        const auto                                    *root = shader->GetRootSignature();
        if (!root)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader root signature is missing"};

        auto           &backend      = context.GetD3D12Backend();
        const bool      unifiedHeaps = context.UsesUnifiedHeaps();
        const SyncPoint usePoint{context.GetTimelineId(), context.ExpectedValue(slot)};

        D3D12ResolvedBindings result;
        for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
            if (!groups[set].group)
                continue;
            const auto [cached, materialize] = cache.try_emplace(groups[set].group.get());
            auto      &snapshot              = cached->second;

            SmallVector<ResolvedDescWrite, 16> descWrites;
            BindingGroupCacheKey               bgKey{};
            bool                               allPersistent = unifiedHeaps;
            if (materialize && unifiedHeaps) {
                bgKey.layoutFingerprint = shader->GetReflectionFingerprint();
                bgKey.set               = set;
            }
            samplerScratch.clear();

            for (const auto &resource : shader->GetReflection().resources) {
                if (resource.set != set)
                    continue;
                if (resource.type == ShaderResourceType::SAMPLER) {
                    if (!materialize)
                        continue;
                    const auto *binding = samplersLookup.Find(set, resource.binding);
                    Sampler    *rawSmp  = binding ? resolved.FindSampler(binding->sampler) : nullptr;
                    if (!rawSmp || rawSmp->GetDevice() != &device)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or foreign sampler handle"};
                    samplerScratch.push_back(static_cast<const D3D12Sampler *>(rawSmp)->GetNativeDesc());
                    continue;
                }
                if (resource.type == ShaderResourceType::SAMPLED_IMAGE || resource.type == ShaderResourceType::STORAGE_IMAGE) {
                    if (!materialize)
                        continue;
                    const auto *binding = imagesLookup.Find(set, resource.binding);
                    if (!binding)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute image binding"};
                    auto      *image    = images[binding->image.index];
                    const bool storage  = resource.type == ShaderResourceType::STORAGE_IMAGE;
                    const auto viewRes  = ResolveFrameImageView(*binding, image->GetDescriptor(), storage);
                    if (const auto *error = std::get_if<FrameError>(&viewRes))
                        return *error;
                    const auto &view = std::get<RasterImageView>(viewRes);

                    ResolvedDescWrite w{};
                    w.kind      = storage ? ResolvedDescKind::UAV_IMAGE : ResolvedDescKind::SRV_IMAGE;
                    w.image     = image;
                    w.imageView = view;
                    descWrites.push_back(w);

                    if (allPersistent) {
                        const auto &gImg = data.images[binding->image.index];
                        if (gImg.transient || gImg.surface.IsValid() || !gImg.image.IsValid() ||
                            frameBindings.images[binding->image.index].IsBorrowed()) {
                            allPersistent = false;
                        } else {
                            BindingGroupResourceEntry entry{};
                            entry.binding        = resource.binding;
                            entry.kind           = BindingGroupResourceKind::IMAGE;
                            entry.handleIndex    = gImg.image.index;
                            entry.handleGen      = gImg.image.generation;
                            entry.bindingVersion = image->GetBindingVersion();
                            entry.imageView      = view;
                            entry.extraFlags     = storage ? 1u : 0u;
                            bgKey.resources.push_back(entry);
                        }
                    }
                    continue;
                }

                const auto *binding = buffersLookup.Find(set, resource.binding);
                if (!binding)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute buffer binding"};
                auto *buffer = buffers[binding->range.buffer.index];
                if (resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) {
                    const auto rangeRes = ResolveFrameBufferRange(*binding, buffer->GetSize());
                    if (const auto *error = std::get_if<FrameError>(&rangeRes))
                        return *error;
                    const auto offset = std::get<RasterBufferRange>(rangeRes).offset;
                    const auto padded = (binding->range.size + 255u) & ~uint64_t{255u};
                    if (!buffer->GetDescriptor().usage.TestBit(BufferUsageFlagBit::UNIFORM) ||
                        buffer->GetDescriptor().memory == MemoryType::GPU_TO_CPU || binding->range.offset % 256u ||
                        binding->dynamicOffset % 256u || binding->range.size > 65536u || padded > buffer->GetSize() - offset)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid compute UBO usage/alignment/range/heap"};
                    const auto address = buffer->GetNativeHandle()->GetGPUVirtualAddress() + offset;
                    if (resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) {
                        bool mapped = false;
                        for (const auto &mapping : root->GetDynamicBindings(set)) {
                            if (mapping.binding != resource.binding)
                                continue;
                            if (mapping.category != ShaderNativeCategory::CBV)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid compute root CBV category"};
                            result.uniforms.push_back({mapping.root, address, mapping.category});
                            mapped = true;
                        }
                        if (!mapped)
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute root CBV"};
                    } else if (materialize) {
                        ResolvedDescWrite w{};
                        w.kind   = ResolvedDescKind::CBV_BUFFER;
                        w.buffer = buffer;
                        w.offset = offset;
                        w.range  = padded;
                        descWrites.push_back(w);

                        if (allPersistent) {
                            const auto &gBuf = data.buffers[binding->range.buffer.index];
                            if (gBuf.transient.has_value() || !gBuf.buffer.IsValid() || backend.IsInternalUploadPage(gBuf.buffer)) {
                                allPersistent = false;
                            } else {
                                BindingGroupResourceEntry entry{};
                                entry.binding        = resource.binding;
                                entry.kind           = BindingGroupResourceKind::BUFFER;
                                entry.handleIndex    = gBuf.buffer.index;
                                entry.handleGen      = gBuf.buffer.generation;
                                entry.bindingVersion = buffer->GetBindingVersion();
                                entry.offset         = offset;
                                entry.range          = padded;
                                entry.extraFlags     = 0u;
                                bgKey.resources.push_back(entry);
                            }
                        }
                    }
                } else {
                    if (resource.type != ShaderResourceType::STORAGE_BUFFER && resource.type != ShaderResourceType::STORAGE_BUFFER_DYNAMIC)
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported compute buffer resource"};
                    if (resource.access == ShaderResourceAccess::READ_ONLY && binding->access != FrameAccessMode::READ)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Read-only storage buffer requires read access"};
                    const auto rangeRes = ResolveFrameBufferRange(*binding, buffer->GetSize());
                    if (const auto *error = std::get_if<FrameError>(&rangeRes))
                        return *error;
                    const auto &range = std::get<RasterBufferRange>(rangeRes);
                    if (const auto error = buffer->CheckStorageRange(resource, range.offset, range.size))
                        return *error;
                    if (resource.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                        bool mapped = false;
                        for (const auto &mapping : root->GetDynamicBindings(set)) {
                            if (mapping.binding != resource.binding)
                                continue;
                            const auto expected =
                                resource.access == ShaderResourceAccess::READ_ONLY ? ShaderNativeCategory::SRV : ShaderNativeCategory::UAV;
                            if (mapping.category != expected)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid compute root storage category"};
                            result.uniforms.push_back(
                                {mapping.root, buffer->GetNativeHandle()->GetGPUVirtualAddress() + range.offset, mapping.category});
                            mapped = true;
                        }
                        if (!mapped)
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute root storage binding"};
                    } else if (materialize) {
                        ResolvedDescWrite w{};
                        w.kind     = ResolvedDescKind::STORAGE_BUFFER;
                        w.buffer   = buffer;
                        w.offset   = range.offset;
                        w.range    = range.size;
                        w.resource = &resource;
                        descWrites.push_back(w);

                        if (allPersistent) {
                            const auto &gBuf = data.buffers[binding->range.buffer.index];
                            if (gBuf.transient.has_value() || !gBuf.buffer.IsValid() || backend.IsInternalUploadPage(gBuf.buffer)) {
                                allPersistent = false;
                            } else {
                                BindingGroupResourceEntry entry{};
                                entry.binding        = resource.binding;
                                entry.kind           = BindingGroupResourceKind::BUFFER;
                                entry.handleIndex    = gBuf.buffer.index;
                                entry.handleGen      = gBuf.buffer.generation;
                                entry.bindingVersion = buffer->GetBindingVersion();
                                entry.offset         = range.offset;
                                entry.range          = range.size;
                                entry.extraFlags     = (1u << 31u) | (static_cast<uint32_t>(resource.access) << 28u) |
                                                       (static_cast<uint32_t>(resource.bufferKind) << 24u) |
                                                       (resource.elementStride & 0x00FFFFFFu);
                                bgKey.resources.push_back(entry);
                            }
                        }
                    }
                }
            }

            if (materialize && !descWrites.empty()) {
                const uint32_t count     = static_cast<uint32_t>(descWrites.size());
                const uint32_t blockSize = PowerOfTwoBlockAllocator::RoundUpPow2(count);
                auto           writeFn   = [&](D3D12_CPU_DESCRIPTOR_HANDLE dst) {
                    WriteD3D12DescriptorTable(device, {descWrites.begin(), descWrites.size()}, dst);
                };

                bool resolvedInRegion2 = false;
                if (allPersistent && !bgKey.resources.empty() && bgKey.layoutFingerprint != 0u && backend.GetRegion2Capacity() >= blockSize) {
                    bgKey.descriptorCount = blockSize;
                    bgKey.ComputeHash();
                    auto acquired = backend.AcquireRegion2BindingGroup(std::move(bgKey), count, usePoint, writeFn);
                    if (auto *r2 = std::get_if<D3D12Region2BindingResult>(&acquired)) {
                        encoder.resources = r2->heap;
                        for (const auto &table : root->GetDescriptorTables(set)) {
                            if (!table.sampler)
                                snapshot.push_back({table.root, r2->gpu});
                        }
                        if (r2->hit) {
                            ++bgHits;
                        } else {
                            ++bgMisses;
                        }
                        resolvedInRegion2 = true;
                    } else if (const auto *err = std::get_if<FrameError>(&acquired); err && err->code != FrameErrorCode::OUT_OF_MEMORY) {
                        return *err;
                    } else {
                        ++bgMisses;
                    }
                }

                if (!resolvedInRegion2) {
                    auto allocated = context.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count);
                    if (auto *error = std::get_if<FrameError>(&allocated))
                        return std::move(*error);
                    auto &range       = std::get<D3D12FrameDescriptors>(allocated);
                    encoder.resources = range.heap;
                    writeFn(range.cpu);
                    for (const auto &table : root->GetDescriptorTables(set)) {
                        if (!table.sampler)
                            snapshot.push_back({table.root, range.gpu});
                    }
                }
            }

            if (materialize && !samplerScratch.empty()) {
                auto allocated = context.AcquireSamplerTable(slot, samplerScratch);
                if (auto *error = std::get_if<FrameError>(&allocated))
                    return std::move(*error);
                auto &range      = std::get<D3D12SamplerTableAllocation>(allocated);
                encoder.samplers = range.heap;
                for (const auto &table : root->GetDescriptorTables(set)) {
                    if (table.sampler)
                        snapshot.push_back({table.root, range.gpu});
                }
            }

            result.tables.insert(result.tables.end(), snapshot.begin(), snapshot.end());
        }
        return result;
    }

    std::optional<FrameError> D3D12CompileState::ValidateCapabilities()
    {
        if (auto error = ValidateFrameFormatFeatures(data, analysis, [&](PixelFormat format) { return device.GetFormatFeatureFlags(format); }))
            return error;
        depthResolve = std::any_of(analysis.livePasses.begin(), analysis.livePasses.end(), [&](auto index) {
            const auto *raster = std::get_if<FrameRasterPass>(&data.passes[index]);
            return raster && raster->depth && raster->depth->resolve;
        });
        if (depthResolve) {
            if (!context.GetD3D12Backend().GetCapabilities().supportsDepthStencilResolve)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Depth/stencil MSAA resolve is disabled or unsupported"};
            if (auto error = device.CheckDepthResolveSupport())
                return error;
        }
        for (auto index : analysis.usedImages) {
            const auto &desc = data.images[index].descriptor;
            if (desc.format == PixelFormat::R8_UNORM || desc.format == PixelFormat::R16_SFLOAT || desc.format == PixelFormat::RG16_SFLOAT ||
                desc.format == PixelFormat::RG32_SFLOAT || desc.format == PixelFormat::RGBA16_SFLOAT || desc.format == PixelFormat::RGBA32_SFLOAT ||
                desc.format == PixelFormat::R32_SFLOAT) {
                const auto features = device.GetFormatFeatureFlags(desc.format);
                if ((desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET) && !features.TestBit(PixelFormatFeatureFlagBit::COLOR)) ||
                    (desc.usage.TestBit(ImageUsageFlagBit::SAMPLED) && !features.TestBit(PixelFormatFeatureFlagBit::SAMPLE)))
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Color render/sample usage is unavailable"};
            }
            if (desc.format == PixelFormat::D32 && desc.usage.TestBit(ImageUsageFlagBit::SAMPLED) &&
                !device.GetFormatFeatureFlags(PixelFormat::R32_SFLOAT).TestBit(PixelFormatFeatureFlagBit::SAMPLE))
                return FrameError{FrameErrorCode::UNSUPPORTED, "D32 float sampling is unavailable"};
            if (desc.samples == SampleCount::X1)
                continue;
            auto quality = device.CheckMultisampleQuality(FromPixelFormat(desc.format), static_cast<UINT>(desc.samples));
            if (auto *error = std::get_if<FrameError>(&quality))
                return std::move(*error);
            if (!std::get<UINT>(quality))
                return FrameError{FrameErrorCode::UNSUPPORTED, "MSAA sample count is unavailable"};
        }
        return {};
    }

    std::optional<FrameError> D3D12CompileState::PrepareResources()
    {
        scratch.Reset();

        RenderPassMergePolicy dx12Policy{};
        dx12Policy.allowPassClustering             = false;
        dx12Policy.allowSubpassMerge               = false;
        dx12Policy.allowInputAttachments           = false;
        dx12Policy.allowDepthInputAttachment       = false;
        dx12Policy.allowIndependentOutputRemapping = false;
        dx12Policy.allowSparseColorSlots           = false;
        dx12Policy.allowTailResolveMerge           = false;
        dx12Policy.supportsMemoryless              = false;
        dx12Policy.elideDeadTransientStores        = false;
        auto planned = PlanRenderPasses(data, analysis, dx12Policy);
        if (auto *error = std::get_if<FrameError>(&planned))
            return std::move(*error);
        const auto                &rpPlan = std::get<RenderPassPlan>(planned);
        FrameTransientAcquireHints hints{rpPlan.scheduledBufferLifetimes, rpPlan.scheduledImageLifetimes, rpPlan.memorylessImages,
                                         rpPlan.transientInputAttachmentImages};
        const auto poolBefore = device.GetTransientPool().GetStats();
        auto       allocated  = device.GetTransientPool().Acquire(data, analysis, &hints, &resolvedHandles);
        if (auto *error = std::get_if<FrameError>(&allocated))
            return std::move(*error);
        const auto poolAfter = device.GetTransientPool().GetStats();
        if (poolAfter.allocations > poolBefore.allocations)
            plan->nativeObjectsCreated += static_cast<uint32_t>(poolAfter.allocations - poolBefore.allocations);
        if (poolAfter.heapAllocations > poolBefore.heapAllocations)
            plan->nativeObjectsCreated += static_cast<uint32_t>(poolAfter.heapAllocations - poolBefore.heapAllocations);

        plan->resources               = std::move(std::get<FrameResourceBindings>(allocated));
        plan->livePasses              = analysis.livePasses;
        plan->finalImageContents      = analysis.finalImageContents;
        plan->elidedStoreOps          = 0;
        plan->encoder                 = context.AcquireEncoder();
        encoder                       = plan->encoder.get();
        encoder->requiresDepthResolve = depthResolve;
        // Pre-bind unified shader-visible heaps only when active on this backend (disabled on fallback/force-disable).
        if (context.UsesUnifiedHeaps()) {
            if (const auto *bindless = device.GetBindlessTable()) {
                encoder->resources = bindless->GetResourceHeap();
                encoder->samplers  = bindless->GetSamplerHeap();
            }
        }
        scratch.buffers.resize(data.buffers.size(), nullptr);
        scratch.images.resize(data.images.size(), nullptr);
        scratch.heaps.resize(data.buffers.size(), D3D12_HEAP_TYPE_DEFAULT);
        scratch.bufferStates.resize(data.buffers.size(), D3D12_RESOURCE_STATE_COMMON);
        if (scratch.imageStates.size() < data.images.size())
            scratch.imageStates.resize(data.images.size());
        if (scratch.imageReady.size() < data.images.size())
            scratch.imageReady.resize(data.images.size());
        for (auto i : analysis.usedBuffers) {
            const auto &input = data.buffers[i];
            if (!plan->resources.buffers[i] || plan->resources.buffers[i]->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto *buffer = static_cast<D3D12Buffer *>(plan->resources.buffers[i].Get());
            if (buffer->GetSize() != input.size)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            scratch.heaps[i] = FromMemoryType(buffer->GetDescriptor().memory);
            if (!SupportedBoundary(input, scratch.heaps[i]))
                return FrameError{FrameErrorCode::UNSUPPORTED};
            scratch.buffers[i]      = buffer;
            scratch.bufferStates[i] = BufferState(input.initial);
        }
        uint32_t targets = 0, depthTargets = 0;
        for (auto index : analysis.livePasses) {
            if (const auto *raster = std::get_if<FrameRasterPass>(&data.passes[index])) {
                const auto resolvedColors = ResolveColorAttachments(*raster);
                if (const auto *error = std::get_if<FrameError>(&resolvedColors))
                    return *error;
                targets += std::get<ResolvedRasterColors>(resolvedColors).count;
                if (raster->depth)
                    ++depthTargets;
            } else if (const auto *clear = std::get_if<ClearImagePass>(&data.passes[index])) {
                const uint32_t count = clear->range.layers * clear->range.levels;
                if (data.images[clear->image.index].descriptor.format == PixelFormat::D32)
                    depthTargets += count;
                else
                    targets += count;
            }
        }
        if (targets) {
            auto allocation = context.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets);
            if (auto *error = std::get_if<FrameError>(&allocation))
                return std::move(*error);
            auto &range            = std::get<D3D12FrameDescriptors>(allocation);
            encoder->renderTargets = std::move(range.heap);
            nextTarget             = range.cpu;
        }
        if (depthTargets) {
            auto allocation = context.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, depthTargets);
            if (auto *error = std::get_if<FrameError>(&allocation))
                return std::move(*error);
            auto &range           = std::get<D3D12FrameDescriptors>(allocation);
            encoder->depthTargets = std::move(range.heap);
            nextDepth             = range.cpu;
        }
        for (auto i : analysis.usedImages) {
            const auto &input = data.images[i];
            if (!plan->resources.images[i] || plan->resources.images[i]->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto       *image = static_cast<D3D12Image *>(plan->resources.images[i].Get());
            const auto &a     = input.descriptor;
            const auto &b     = image->GetDescriptor();
            if (!IsSameImageStorage(a, b))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            const auto native = image->GetNativeHandle()->GetDesc();
            if (native.MipLevels != b.mipLevels || native.DepthOrArraySize != b.arrayLayers)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Native image subresources do not match the declaration"};
            if (b.memory != MemoryType::GPU_ONLY || b.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                return FrameError{FrameErrorCode::UNSUPPORTED};
            auto validUsage = [&](ImageLayout state) {
                return state == ImageLayout::SHADER_READ_ONLY  ? b.usage.TestBit(ImageUsageFlagBit::SAMPLED)
                       : state == ImageLayout::COLOR_ATTACHMENT ? b.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET)
                       : (state == ImageLayout::DEPTH_STENCIL_ATTACHMENT || state == ImageLayout::DEPTH_STENCIL_READ_ONLY)
                           ? b.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL)
                       : state == ImageLayout::TRANSFER_SRC ? b.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)
                       : state == ImageLayout::TRANSFER_DST ? b.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)
                                                            : true;
            };
            const auto count = b.mipLevels * b.arrayLayers;
            for (uint32_t subresource = 0; subresource < count; ++subresource) {
                if (!SupportedImageBoundary(input.initial.At(subresource)) || !SupportedImageBoundary(input.final.At(subresource)))
                    return FrameError{FrameErrorCode::UNSUPPORTED};
                if (!validUsage(input.initial.At(subresource)) || !validUsage(input.final.At(subresource)))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            }
            scratch.images[i] = image;
            if (plan->resources.imageBacking[i] == i) {
                scratch.imageStates[i].clear();
                scratch.imageStates[i].reserve(count);
                const auto *persisted =
                    input.transient && i < plan->resources.imageNativeStates.size() ? plan->resources.imageNativeStates[i].get() : nullptr;
                if (persisted && persisted->size() == count) {
                    for (uint32_t subresource = 0; subresource < count; ++subresource)
                        scratch.imageStates[i].push_back(static_cast<D3D12_RESOURCE_STATES>((*persisted)[subresource]));
                } else {
                    auto                         trackedMutex = context.GetD3D12Backend().GetTrackedStateMutex();
                    std::unique_lock<std::mutex> stateLock;
                    if (trackedMutex)
                        stateLock = std::unique_lock<std::mutex>(*trackedMutex, std::defer_lock);
                    for (uint32_t subresource = 0; subresource < count; ++subresource) {
                        const ImageLayout initialLayout = input.initial.At(subresource);
                        if (initialLayout == ImageLayout::UNDEFINED && !input.transient) {
                            if (trackedMutex && !stateLock.owns_lock())
                                stateLock.lock();
                            scratch.imageStates[i].push_back(image->GetTrackedState(subresource));
                        } else {
                            scratch.imageStates[i].push_back(ImageState(initialLayout));
                        }
                    }
                }
                scratch.imageReady[i].assign(scratch.imageStates[i].size(), false);
                const auto initialized = ResolveInitializedImageContents(input);
                if (const auto *error = std::get_if<FrameError>(&initialized))
                    return *error;
                const auto &contents = std::get<ResolvedImageContents>(initialized);
                auto        span     = contents.ranges.begin();
                for (uint32_t subresource = 0; subresource < scratch.imageReady[i].size(); ++subresource) {
                    while (span != contents.ranges.end() && span->end <= contents.subresourceOffsets[subresource])
                        ++span;
                    scratch.imageReady[i][subresource] = span != contents.ranges.end() && span->begin < contents.subresourceOffsets[subresource + 1];
                }
            }
        }
        scratch.bufferOwners.assign(scratch.buffers.size(), UINT32_MAX);
        if (scratch.imageOwners.size() < scratch.images.size())
            scratch.imageOwners.resize(scratch.images.size());
        for (auto i : analysis.usedImages)
            scratch.imageOwners[i].assign(scratch.imageStates[i].size(), UINT32_MAX);
        if (scratch.aliasBufferPreds.size() < scratch.buffers.size())
            scratch.aliasBufferPreds.resize(scratch.buffers.size());
        if (scratch.aliasImagePreds.size() < scratch.images.size())
            scratch.aliasImagePreds.resize(scratch.images.size());
        scratch.aliasBufferActivated.assign(scratch.buffers.size(), 0);
        scratch.aliasImageActivated.assign(scratch.images.size(), 0);
        for (const auto &dep : plan->resources.heapAliasDependencies) {
            const uint32_t prevPhys =
                dep.prevIsImage ? plan->resources.imageBacking[dep.prevResource] : plan->resources.bufferBacking[dep.prevResource];
            const uint32_t nextPhys =
                dep.nextIsImage ? plan->resources.imageBacking[dep.nextResource] : plan->resources.bufferBacking[dep.nextResource];
            if (dep.nextIsImage)
                scratch.aliasImagePreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
            else
                scratch.aliasBufferPreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
        }
        return {};
    }

    void D3D12CompileState::ActivateAliasedBuffer(uint32_t physical, std::vector<D3D12_RESOURCE_BARRIER> &out)
    {
        if (physical >= scratch.aliasBufferActivated.size() || scratch.aliasBufferActivated[physical])
            return;
        const bool hasPreds = !scratch.aliasBufferPreds[physical].empty();
        const bool aliased  = physical < plan->resources.bufferHeapAliased.size() && plan->resources.bufferHeapAliased[physical];
        if (!hasPreds && !aliased)
            return;
        scratch.aliasBufferActivated[physical] = 1;
        ID3D12Resource *after                  = scratch.buffers[physical]->GetNativeHandle();
        if (hasPreds) {
            for (const auto &pred : scratch.aliasBufferPreds[physical]) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                barrier.Aliasing.pResourceBefore = pred.isImage ? scratch.images[pred.physical]->GetNativeHandle()
                                                                : scratch.buffers[pred.physical]->GetNativeHandle();
                barrier.Aliasing.pResourceAfter  = after;
                out.push_back(barrier);
            }
        } else {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            barrier.Aliasing.pResourceBefore = nullptr;
            barrier.Aliasing.pResourceAfter  = after;
            out.push_back(barrier);
        }
    }

    void D3D12CompileState::ActivateAliasedImage(uint32_t physical, std::vector<D3D12_RESOURCE_BARRIER> &out)
    {
        if (physical >= scratch.aliasImageActivated.size() || scratch.aliasImageActivated[physical])
            return;
        const bool hasPreds = !scratch.aliasImagePreds[physical].empty();
        const bool aliased  = physical < plan->resources.imageHeapAliased.size() && plan->resources.imageHeapAliased[physical];
        if (!hasPreds && !aliased)
            return;
        scratch.aliasImageActivated[physical] = 1;
        ID3D12Resource *after                 = scratch.images[physical]->GetNativeHandle();
        if (hasPreds) {
            for (const auto &pred : scratch.aliasImagePreds[physical]) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                barrier.Aliasing.pResourceBefore = pred.isImage ? scratch.images[pred.physical]->GetNativeHandle()
                                                                : scratch.buffers[pred.physical]->GetNativeHandle();
                barrier.Aliasing.pResourceAfter  = after;
                out.push_back(barrier);
            }
        } else {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            barrier.Aliasing.pResourceBefore = nullptr;
            barrier.Aliasing.pResourceAfter  = after;
            out.push_back(barrier);
        }
    }

    void D3D12CompileState::Access(uint32_t                             logical,
                                   uint32_t                             physical,
                                   ID3D12Resource                      *resource,
                                   std::vector<D3D12_RESOURCE_STATES>  &states,
                                   std::vector<uint32_t>               &owners,
                                   D3D12_RESOURCE_STATES                target,
                                   std::vector<D3D12_RESOURCE_BARRIER> &out,
                                   uint32_t                             subresource,
                                   std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut)
    {
        if (states[physical] == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type          = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = resource;
            out.push_back(barrier);
        } else if (owners[physical] != UINT32_MAX && owners[physical] != logical && states[physical] == target &&
                   target != D3D12_RESOURCE_STATE_COMMON) {
            auto &splitOut = aliasingOut ? *aliasingOut : out;
            splitOut.push_back(Transition(resource, states[physical], D3D12_RESOURCE_STATE_COMMON, subresource));
            states[physical] = D3D12_RESOURCE_STATE_COMMON;
        }
        owners[physical] = logical;
        if (states[physical] != target) {
            out.push_back(Transition(resource, states[physical], target, subresource));
            states[physical] = target;
        }
    }

    void D3D12CompileState::BufferBarrier(uint32_t                             i,
                                          D3D12_RESOURCE_STATES                target,
                                          std::vector<D3D12_RESOURCE_BARRIER> &out,
                                          std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut)
    {
        if (scratch.heaps[i] == D3D12_HEAP_TYPE_DEFAULT) {
            const auto physical = plan->resources.bufferBacking[i];
            ActivateAliasedBuffer(physical, aliasingOut ? *aliasingOut : out);
            Access(i, physical, scratch.buffers[i]->GetNativeHandle(), scratch.bufferStates, scratch.bufferOwners, target, out,
                   D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, aliasingOut);
        }
    }

    void D3D12CompileState::ImageBarrier(uint32_t                             i,
                                         D3D12_RESOURCE_STATES                target,
                                         std::vector<D3D12_RESOURCE_BARRIER> &out,
                                         const ImageSubRange                 &range,
                                         std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut)
    {
        const auto physical = plan->resources.imageBacking[i];
        ActivateAliasedImage(physical, aliasingOut ? *aliasingOut : out);
        const auto mips = data.images[i].descriptor.mipLevels;
        for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer)
            for (uint32_t mip = range.baseLevel; mip < range.baseLevel + range.levels; ++mip) {
                const auto subresource = layer * mips + mip;
                Access(i, subresource, scratch.images[i]->GetNativeHandle(), scratch.imageStates[physical], scratch.imageOwners[physical], target, out,
                       subresource, aliasingOut);
            }
    }

    void D3D12CompileState::ImageWriteBarrier(uint32_t              i,
                                              D3D12_RESOURCE_STATES target,
                                              D3D12EncodeTask      &task,
                                              const ImageSubRange  &range,
                                              bool                  needsInitialization)
    {
        const auto physical        = plan->resources.imageBacking[i];
        const auto mips            = data.images[i].descriptor.mipLevels;
        const auto usage           = data.images[i].descriptor.usage;
        const bool depth           = usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL);
        const auto initializeState = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        const bool canDiscard      = depth || usage.TestBit(ImageUsageFlagBit::RENDER_TARGET);
        for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer)
            for (uint32_t mip = range.baseLevel; mip < range.baseLevel + range.levels; ++mip) {
                const auto subresource = layer * mips + mip;
                const bool discard     = needsInitialization && !scratch.imageReady[physical][subresource] && canDiscard;
                ImageBarrier(i, discard ? initializeState : target, task.before, {mip, 1, layer, 1}, &task.beforeAliasing);
                scratch.imageReady[physical][subresource] = true;
                if (!discard)
                    continue;
                scratch.imageStates[physical][subresource] = target;
                task.initializeImages.push_back(Transition(scratch.images[i]->GetNativeHandle(), initializeState, target, subresource));
            }
    }

    bool D3D12CompileState::ValidBufferUsage(uint32_t i, bool source) const
    {
        return scratch.buffers[i]->GetDescriptor().usage.TestBit(source ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST) &&
               scratch.heaps[i] != (source ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD);
    }

    std::optional<FrameError> D3D12CompileState::PrepareTransferBuffers(uint32_t index, D3D12EncodeTask &task)
    {
        auto &used = scratch.transferBufferUsed;
        used.assign(scratch.buffers.size(), 0u);
        for (const auto &use : analysis.passResourceUses[index].buffers) {
            const auto logical  = use.range.buffer.index;
            const auto physical = plan->resources.bufferBacking[logical];
            const bool source   = use.kind == FrameBufferUseKind::COPY_SOURCE;
            if (!ValidBufferUsage(logical, source))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            if (!used[physical])
                BufferBarrier(logical, source ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST, task.before, &task.beforeAliasing);
            used[physical] = 1u;
        }
        return {};
    }

    std::optional<FrameError>
    D3D12CompileState::PrepareInputs(uint32_t index, D3D12EncodeTask &task, std::optional<ReadOnlyDepthTarget> readOnlyDepth)
    {
        struct Read {
            uint32_t              logical = UINT32_MAX;
            D3D12_RESOURCE_STATES state   = D3D12_RESOURCE_STATE_COMMON;
        };
        const auto shaderReadState = [](ShaderStageFlags stages) {
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
            if (!stages || stages.TestBit(ShaderStageFlagBit::FS))
                state |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            if (!stages || stages.TestBit(ShaderStageFlagBit::VS) || stages.TestBit(ShaderStageFlagBit::CS))
                state |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            return state;
        };
        std::map<uint32_t, Read> reads;
        const auto              &uses = analysis.passResourceUses[index];
        for (const auto &use : uses.buffers) {
            const auto logical = use.range.buffer.index;
            if (scratch.heaps[logical] == D3D12_HEAP_TYPE_READBACK ||
                !scratch.buffers[logical]->GetDescriptor().usage.TestBit(FrameBufferUseUsage(use.kind)))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader buffer lacks its declared usage or readable heap"};
            auto state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
            if (use.kind == FrameBufferUseKind::INDEX)
                state = D3D12_RESOURCE_STATE_INDEX_BUFFER;
            else if (use.kind == FrameBufferUseKind::INDIRECT)
                state = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            else if (use.kind == FrameBufferUseKind::STORAGE) {
                ShaderResource resource;
                resource.type          = ShaderResourceType::STORAGE_BUFFER;
                resource.access        = use.resourceAccess;
                resource.bufferKind    = use.bufferKind;
                resource.elementStride = use.elementStride;
                if (const auto error = scratch.buffers[logical]->CheckStorageRange(resource, use.range.offset, use.range.size))
                    return *error;
                state = use.resourceAccess == ShaderResourceAccess::READ_ONLY ? shaderReadState(use.stages) : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            auto &read = reads[plan->resources.bufferBacking[logical]];
            if (read.state && ((read.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
                return FrameError{FrameErrorCode::UNSUPPORTED, "Writable storage cannot share a pass with another buffer view class"};
            read.logical = logical;
            read.state |= state;
        }
        for (const auto &[physical, read] : reads)
            BufferBarrier(read.logical, read.state, task.before, &task.beforeAliasing);
        std::map<std::pair<uint32_t, uint32_t>, Read> imageReads;
        if (readOnlyDepth) {
            auto &entry   = imageReads[{readOnlyDepth->physical, readOnlyDepth->subresource}];
            entry.logical = readOnlyDepth->logical;
            entry.state |= D3D12_RESOURCE_STATE_DEPTH_READ;
        }
        for (const auto &use : uses.images) {
            if (use.kind != FrameImageUseKind::SAMPLED && use.kind != FrameImageUseKind::STORAGE)
                continue;
            const bool storage = use.kind == FrameImageUseKind::STORAGE;
            if (!scratch.images[use.image.index]->GetDescriptor().usage.TestBit(storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader image lacks its declared usage"};
            const auto logical  = use.image.index;
            const auto physical = plan->resources.imageBacking[logical];
            const auto mips     = data.images[logical].descriptor.mipLevels;
            const auto state    = storage ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : shaderReadState(use.stages);
            for (uint32_t layer = use.range.baseLayer; layer < use.range.baseLayer + use.range.layers; ++layer)
                for (uint32_t mip = use.range.baseLevel; mip < use.range.baseLevel + use.range.levels; ++mip) {
                    auto &read = imageReads[{physical, layer * mips + mip}];
                    if (read.state && ((read.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)))
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Writable storage cannot share a pass with a sampled image view"};
                    read.logical = logical;
                    read.state |= state;
                }
        }
        for (const auto &[key, read] : imageReads) {
            const auto          mips = data.images[read.logical].descriptor.mipLevels;
            const ImageSubRange sub{key.second % mips, 1, key.second / mips, 1};
            if (read.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                ImageWriteBarrier(read.logical, read.state, task, sub, true);
            else
                ImageBarrier(read.logical, read.state, task.before, sub, &task.beforeAliasing);
        }
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompileRasterBindings(const RasterDraw &draw, D3D12Shader *shader, D3D12GraphDraw &native)
    {
        auto bindings = ResolveD3D12Bindings(device, context, slot, data, plan->resources, resolvedHandles, shader, draw.groups, scratch.buffers,
                                             scratch.images, *encoder, bindingGroups, scratch.samplerDescs, plan->bindingGroupCacheHits,
                                             plan->bindingGroupCacheMisses);
        if (const auto *error = std::get_if<FrameError>(&bindings))
            return *error;
        auto resolved = std::get<D3D12ResolvedBindings>(std::move(bindings));
        for (const auto &table : resolved.tables)
            native.tables.push_back({table.root, table.descriptor});
        for (const auto &uniform : resolved.uniforms) {
            if (uniform.category != ShaderNativeCategory::CBV)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Raster dynamic storage buffers are not supported"};
            native.uniforms.push_back({uniform.root, uniform.address});
        }
        return {};
    }
} // namespace sky::aurora::d3d12_rdg
