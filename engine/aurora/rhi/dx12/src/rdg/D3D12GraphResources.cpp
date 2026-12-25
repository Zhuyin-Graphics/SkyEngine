#include "D3D12GraphInternal.h"

#include "D3D12BindlessTable.h"
#include <D3D12Sampler.h>
#include <algorithm>
#include <aurora/rdg/FrameBindingLookup.h>
#include <common/RenderPassPlanner.h>
#include <rdg/D3D12RenderBackend.h>

namespace sky::aurora::d3d12_rdg {
    std::variant<FrameError, D3D12ResolvedBindings> ResolveD3D12Bindings(D3D12Device                     &device,
                                                                         D3D12RenderBackend              &backend,
                                                                         BackendFrameSlot                 slot,
                                                                         const ResolvedFrameGraphHandles &resolved,
                                                                         D3D12Shader                     *shader,
                                                                         const FrameBindingGroups        &groups,
                                                                         std::span<D3D12Buffer *const>    buffers,
                                                                         std::span<D3D12Image *const>     images,
                                                                         D3D12FrameEncoder               &encoder,
                                                                         D3D12BindingCache               &cache)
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
        D3D12ResolvedBindings result;
        for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
            if (!groups[set].group)
                continue;
            const auto [cached, materialize] = cache.try_emplace(groups[set].group.get());
            auto      &snapshot              = cached->second;
            const auto count =
                std::count_if(shader->GetReflection().resources.begin(), shader->GetReflection().resources.end(), [&](const auto &r) {
                    return r.set == set && r.type != ShaderResourceType::SAMPLER && r.type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC &&
                           r.type != ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                });
            const auto samplerCount = static_cast<uint32_t>(
                std::count_if(passBindings.samplers.begin(), passBindings.samplers.end(), [&](const auto &b) { return b.set == set; }));
            D3D12_CPU_DESCRIPTOR_HANDLE descriptor{};
            if (materialize && count) {
                auto allocated = backend.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, static_cast<uint32_t>(count));
                if (auto *error = std::get_if<FrameError>(&allocated))
                    return std::move(*error);
                auto &range       = std::get<D3D12FrameDescriptors>(allocated);
                encoder.resources = range.heap;
                descriptor        = range.cpu;
                for (const auto &table : root->GetDescriptorTables(set)) {
                    if (!table.sampler)
                        snapshot.push_back({table.root, range.gpu});
                }
            }
            if (materialize && samplerCount) {
                std::vector<D3D12_SAMPLER_DESC> samplerDescs;
                samplerDescs.reserve(samplerCount);
                for (const auto &resource : shader->GetReflection().resources) {
                    if (resource.set != set || resource.type != ShaderResourceType::SAMPLER)
                        continue;
                    const auto *binding = samplersLookup.Find(set, resource.binding);
                    Sampler    *rawSmp  = binding ? resolved.FindSampler(binding->sampler) : nullptr;
                    if (!rawSmp || rawSmp->GetDevice() != &device)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or foreign sampler handle"};
                    samplerDescs.push_back(static_cast<const D3D12Sampler *>(rawSmp)->GetNativeDesc());
                }
                if (!samplerDescs.empty()) {
                    auto allocated = backend.AcquireSamplerTable(slot, samplerDescs);
                    if (auto *error = std::get_if<FrameError>(&allocated))
                        return std::move(*error);
                    auto &range      = std::get<D3D12SamplerTableAllocation>(allocated);
                    encoder.samplers = range.heap;
                    for (const auto &table : root->GetDescriptorTables(set)) {
                        if (table.sampler)
                            snapshot.push_back({table.root, range.gpu});
                    }
                }
            }
            for (const auto &resource : shader->GetReflection().resources) {
                if (resource.set != set)
                    continue;
                if (resource.type == ShaderResourceType::SAMPLER) {
                    continue;
                }
                if (resource.type == ShaderResourceType::SAMPLED_IMAGE || resource.type == ShaderResourceType::STORAGE_IMAGE) {
                    if (!materialize)
                        continue;
                    const auto *binding = imagesLookup.Find(set, resource.binding);
                    if (!binding)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute image binding"};
                    auto      *image = images[binding->image.index];
                    const auto resolved =
                        ResolveFrameImageView(*binding, image->GetDescriptor(), resource.type == ShaderResourceType::STORAGE_IMAGE);
                    if (const auto *error = std::get_if<FrameError>(&resolved))
                        return *error;
                    const auto &view = std::get<RasterImageView>(resolved);
                    const auto  mips = view.mipCount;
                    if (resource.type == ShaderResourceType::SAMPLED_IMAGE) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                        srv.Format =
                            image->GetPixelFormat() == PixelFormat::D32 ? DXGI_FORMAT_R32_FLOAT : FromPixelFormat(image->GetPixelFormat());
                        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        if (view.type == ImageViewType::VIEW_2D_ARRAY) {
                            srv.ViewDimension                  = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                            srv.Texture2DArray.MostDetailedMip = view.baseMip;
                            srv.Texture2DArray.MipLevels       = mips;
                            srv.Texture2DArray.FirstArraySlice = view.baseLayer;
                            srv.Texture2DArray.ArraySize       = view.layerCount;
                        } else {
                            srv.ViewDimension             = D3D12_SRV_DIMENSION_TEXTURE2D;
                            srv.Texture2D.MostDetailedMip = view.baseMip;
                            srv.Texture2D.MipLevels       = mips;
                        }
                        device.GetNativeHandle()->CreateShaderResourceView(image->GetNativeHandle(), &srv, descriptor);
                    } else {
                        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                        uav.Format = FromPixelFormat(image->GetPixelFormat());
                        if (view.type == ImageViewType::VIEW_2D_ARRAY) {
                            uav.ViewDimension                  = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                            uav.Texture2DArray.MipSlice        = view.baseMip;
                            uav.Texture2DArray.FirstArraySlice = view.baseLayer;
                            uav.Texture2DArray.ArraySize       = view.layerCount;
                        } else {
                            uav.ViewDimension      = D3D12_UAV_DIMENSION_TEXTURE2D;
                            uav.Texture2D.MipSlice = view.baseMip;
                        }
                        device.GetNativeHandle()->CreateUnorderedAccessView(image->GetNativeHandle(), nullptr, &uav, descriptor);
                    }
                    descriptor.ptr += device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    continue;
                }
                const auto *binding = buffersLookup.Find(set, resource.binding);
                if (!binding)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing compute buffer binding"};
                auto *buffer = buffers[binding->range.buffer.index];
                if (resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC) {
                    const auto resolved = ResolveFrameBufferRange(*binding, buffer->GetSize());
                    if (const auto *error = std::get_if<FrameError>(&resolved))
                        return *error;
                    const auto offset = std::get<RasterBufferRange>(resolved).offset;
                    const auto padded = (binding->range.size + 255) & ~uint64_t{255};
                    if (!buffer->GetDescriptor().usage.TestBit(BufferUsageFlagBit::UNIFORM) ||
                        buffer->GetDescriptor().memory == MemoryType::GPU_TO_CPU || binding->range.offset % 256 || binding->dynamicOffset % 256 ||
                        binding->range.size > 65536 || padded > buffer->GetSize() - offset)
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
                        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{address, static_cast<UINT>(padded)};
                        device.GetNativeHandle()->CreateConstantBufferView(&cbv, descriptor);
                        descriptor.ptr += device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                } else {
                    if (resource.type != ShaderResourceType::STORAGE_BUFFER && resource.type != ShaderResourceType::STORAGE_BUFFER_DYNAMIC)
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported compute buffer resource"};
                    if (resource.access == ShaderResourceAccess::READ_ONLY && binding->access != FrameAccessMode::READ)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Read-only storage buffer requires read access"};
                    const auto resolved = ResolveFrameBufferRange(*binding, buffer->GetSize());
                    if (const auto *error = std::get_if<FrameError>(&resolved))
                        return *error;
                    const auto &range = std::get<RasterBufferRange>(resolved);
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
                        if (const auto error = buffer->CreateStorageView(descriptor, resource, range.offset, range.size))
                            return *error;
                        descriptor.ptr += device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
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
        auto allocated = device.GetTransientPool().Acquire(data, analysis, slot.epoch, &hints, &resolvedHandles);
        if (auto *error = std::get_if<FrameError>(&allocated))
            return std::move(*error);
        plan->resources               = std::move(std::get<FrameResourceBindings>(allocated));
        plan->livePasses              = analysis.livePasses;
        plan->finalImageContents      = analysis.finalImageContents;
        plan->coordinatorOnly         = false;
        plan->elidedStoreOps          = 0;
        plan->encoder                 = std::make_unique<D3D12FrameEncoder>();
        encoder                       = plan->encoder.get();
        encoder->requiresDepthResolve = depthResolve;
        // Pre-bind unified shader-visible resource and sampler heaps so bindless-only passes always see both heaps.
        if (const auto *bindless = device.GetBindlessTable(); bindless && bindless->GetCapability() == BindlessCapability::INDEX_HEAP) {
            encoder->resources = bindless->GetResourceHeap();
            encoder->samplers  = bindless->GetSamplerHeap();
        }
        buffers.resize(data.buffers.size());
        images.resize(data.images.size());
        heaps.resize(data.buffers.size());
        bufferStates.resize(data.buffers.size());
        imageStates.resize(data.images.size());
        imageReady.resize(data.images.size());
        for (auto i : analysis.usedBuffers) {
            const auto &input = data.buffers[i];
            if (!plan->resources.buffers[i] || plan->resources.buffers[i]->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto *buffer = static_cast<D3D12Buffer *>(plan->resources.buffers[i].Get());
            if (buffer->GetSize() != input.size)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            heaps[i] = FromMemoryType(buffer->GetDescriptor().memory);
            if (!SupportedBoundary(input, heaps[i]))
                return FrameError{FrameErrorCode::UNSUPPORTED};
            buffers[i]      = buffer;
            bufferStates[i] = BufferState(input.initial);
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
            auto allocation = backend.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets);
            if (auto *error = std::get_if<FrameError>(&allocation))
                return std::move(*error);
            auto &range            = std::get<D3D12FrameDescriptors>(allocation);
            encoder->renderTargets = std::move(range.heap);
            nextTarget             = range.cpu;
        }
        if (depthTargets) {
            auto allocation = backend.AllocateDescriptors(slot, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, depthTargets);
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
            images[i] = image;
            if (plan->resources.imageBacking[i] == i) {
                imageStates[i].reserve(count);
                const auto *persisted =
                    input.transient && i < plan->resources.imageNativeStates.size() ? plan->resources.imageNativeStates[i].get() : nullptr;
                if (persisted && persisted->size() == count) {
                    for (uint32_t subresource = 0; subresource < count; ++subresource)
                        imageStates[i].push_back(static_cast<D3D12_RESOURCE_STATES>((*persisted)[subresource]));
                } else {
                    for (uint32_t subresource = 0; subresource < count; ++subresource)
                        imageStates[i].push_back(ImageState(input.initial.At(subresource)));
                }
                imageReady[i].assign(imageStates[i].size(), false);
                const auto initialized = ResolveInitializedImageContents(input);
                if (const auto *error = std::get_if<FrameError>(&initialized))
                    return *error;
                const auto &contents = std::get<ResolvedImageContents>(initialized);
                auto        span     = contents.ranges.begin();
                for (uint32_t subresource = 0; subresource < imageReady[i].size(); ++subresource) {
                    while (span != contents.ranges.end() && span->end <= contents.subresourceOffsets[subresource])
                        ++span;
                    imageReady[i][subresource] = span != contents.ranges.end() && span->begin < contents.subresourceOffsets[subresource + 1];
                }
            }
        }
        bufferOwners.assign(buffers.size(), UINT32_MAX);
        imageOwners.resize(images.size());
        for (auto i : analysis.usedImages)
            imageOwners[i].assign(imageStates[i].size(), UINT32_MAX);
        aliasBufferPreds.assign(buffers.size(), {});
        aliasImagePreds.assign(images.size(), {});
        aliasBufferActivated.assign(buffers.size(), 0);
        aliasImageActivated.assign(images.size(), 0);
        for (const auto &dep : plan->resources.heapAliasDependencies) {
            const uint32_t prevPhys =
                dep.prevIsImage ? plan->resources.imageBacking[dep.prevResource] : plan->resources.bufferBacking[dep.prevResource];
            const uint32_t nextPhys =
                dep.nextIsImage ? plan->resources.imageBacking[dep.nextResource] : plan->resources.bufferBacking[dep.nextResource];
            if (dep.nextIsImage)
                aliasImagePreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
            else
                aliasBufferPreds[nextPhys].push_back({dep.prevIsImage, prevPhys});
        }
        return {};
    }

    void D3D12CompileState::ActivateAliasedBuffer(uint32_t physical, std::vector<D3D12_RESOURCE_BARRIER> &out)
    {
        if (physical >= aliasBufferActivated.size() || aliasBufferActivated[physical])
            return;
        const bool hasPreds = !aliasBufferPreds[physical].empty();
        const bool aliased  = physical < plan->resources.bufferHeapAliased.size() && plan->resources.bufferHeapAliased[physical];
        if (!hasPreds && !aliased)
            return;
        aliasBufferActivated[physical] = 1;
        ID3D12Resource *after          = buffers[physical]->GetNativeHandle();
        if (hasPreds) {
            for (const auto &pred : aliasBufferPreds[physical]) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                barrier.Aliasing.pResourceBefore = pred.isImage ? images[pred.physical]->GetNativeHandle()
                                                                : buffers[pred.physical]->GetNativeHandle();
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
        if (physical >= aliasImageActivated.size() || aliasImageActivated[physical])
            return;
        const bool hasPreds = !aliasImagePreds[physical].empty();
        const bool aliased  = physical < plan->resources.imageHeapAliased.size() && plan->resources.imageHeapAliased[physical];
        if (!hasPreds && !aliased)
            return;
        aliasImageActivated[physical] = 1;
        ID3D12Resource *after         = images[physical]->GetNativeHandle();
        if (hasPreds) {
            for (const auto &pred : aliasImagePreds[physical]) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type                     = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                barrier.Aliasing.pResourceBefore = pred.isImage ? images[pred.physical]->GetNativeHandle()
                                                                : buffers[pred.physical]->GetNativeHandle();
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
        if (heaps[i] == D3D12_HEAP_TYPE_DEFAULT) {
            const auto physical = plan->resources.bufferBacking[i];
            ActivateAliasedBuffer(physical, aliasingOut ? *aliasingOut : out);
            Access(i, physical, buffers[i]->GetNativeHandle(), bufferStates, bufferOwners, target, out, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                   aliasingOut);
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
                Access(i, subresource, images[i]->GetNativeHandle(), imageStates[physical], imageOwners[physical], target, out, subresource,
                       aliasingOut);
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
                const bool discard     = needsInitialization && !imageReady[physical][subresource] && canDiscard;
                ImageBarrier(i, discard ? initializeState : target, task.before, {mip, 1, layer, 1}, &task.beforeAliasing);
                imageReady[physical][subresource] = true;
                if (!discard)
                    continue;
                imageStates[physical][subresource] = target;
                task.initializeImages.push_back(Transition(images[i]->GetNativeHandle(), initializeState, target, subresource));
            }
    }

    bool D3D12CompileState::ValidBufferUsage(uint32_t i, bool source) const
    {
        return buffers[i]->GetDescriptor().usage.TestBit(source ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST) &&
               heaps[i] != (source ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD);
    }

    std::optional<FrameError> D3D12CompileState::PrepareTransferBuffers(uint32_t index, D3D12EncodeTask &task)
    {
        std::vector<bool> used(buffers.size());
        for (const auto &use : analysis.passResourceUses[index].buffers) {
            const auto logical  = use.range.buffer.index;
            const auto physical = plan->resources.bufferBacking[logical];
            const bool source   = use.kind == FrameBufferUseKind::COPY_SOURCE;
            if (!ValidBufferUsage(logical, source))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            if (!used[physical])
                BufferBarrier(logical, source ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST, task.before, &task.beforeAliasing);
            used[physical] = true;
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
            if (heaps[logical] == D3D12_HEAP_TYPE_READBACK || !buffers[logical]->GetDescriptor().usage.TestBit(FrameBufferUseUsage(use.kind)))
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
                if (const auto error = buffers[logical]->CheckStorageRange(resource, use.range.offset, use.range.size))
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
            if (!images[use.image.index]->GetDescriptor().usage.TestBit(storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED))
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
        auto bindings = ResolveD3D12Bindings(device, backend, slot, resolvedHandles, shader, draw.groups, buffers, images, *encoder, bindingGroups);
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
