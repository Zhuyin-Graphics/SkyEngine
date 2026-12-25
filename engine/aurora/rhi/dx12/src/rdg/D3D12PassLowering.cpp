#include "D3D12GraphInternal.h"

#include <algorithm>
#include <common/FrameEncodingDispatcher.h>
#include <limits>
#include <rdg/D3D12RenderBackend.h>

namespace sky::aurora::d3d12_rdg {
    std::variant<FrameError, D3D12ComputeStep> ResolveD3D12Compute(D3D12Device                     &device,
                                                                   D3D12RenderBackend              &backend,
                                                                   BackendFrameSlot                 slot,
                                                                   const ResolvedFrameGraphHandles &resolved,
                                                                   const FrameComputePass          &pass,
                                                                   std::span<D3D12Buffer *const>    buffers,
                                                                   std::span<D3D12Image *const>     images,
                                                                   D3D12FrameEncoder               &encoder,
                                                                   D3D12BindingCache               &cache)
    {
        const auto *direct = std::get_if<CmdDispatch>(&pass.dispatch);
        if (direct &&
            (direct->x > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION || direct->y > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
             direct->z > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute dispatch exceeds device limits"};
        Shader *rawShader = resolved.FindShader(pass.shader);
        if (!rawShader || rawShader->GetDevice() != &device)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute shader belongs to another device"};
        auto *shader = static_cast<D3D12Shader *>(rawShader);
        if (shader->IsGraphics())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute pass requires a compute-only shader"};
        D3D12ComputeStep step;
        if (direct) {
            step.groupsX = direct->x;
            step.groupsY = direct->y;
            step.groupsZ = direct->z;
        } else {
            const auto &arguments = std::get<ComputeIndirectDispatch>(pass.dispatch).arguments;
            step.indirect         = buffers[arguments.buffer.index]->GetNativeHandle();
            step.indirectOffset   = arguments.offset;
            auto signature        = device.GetIndirectSignature(IndirectCommandKind::DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS));
            if (const auto *error = std::get_if<FrameError>(&signature))
                return *error;
            step.indirectSignature = std::get<ComPtr<ID3D12CommandSignature>>(std::move(signature));
        }
        auto pipeline = device.GetFrameComputePipelineCache().Acquire(
            FrameComputePipelineKey{pass.shader, slot.epoch}, [&]() -> std::variant<FrameError, CounterPtr<ComputePipeline>> {
                CounterPtr<D3D12ComputePipeline> created(new D3D12ComputePipeline(device));
                if (!created->Init(ComputePipeline::Descriptor{shader})) {
                    if (FAILED(created->GetCreateResult()))
                        return CompileError(created->GetCreateResult());
                    return FrameError{FrameErrorCode::COMPILE_FAILED, "Compute pipeline creation failed"};
                }
                return CounterPtr<ComputePipeline>(created.Get());
            });
        if (const auto *error = std::get_if<FrameError>(&pipeline))
            return *error;
        step.pipeline.Reset(static_cast<D3D12ComputePipeline *>(std::get<CounterPtr<ComputePipeline>>(pipeline).Get()));
        auto bindings = ResolveD3D12Bindings(device, backend, slot, resolved, shader, pass.groups, buffers, images, encoder, cache);
        if (const auto *error = std::get_if<FrameError>(&bindings))
            return *error;
        auto resolvedBindings      = std::get<D3D12ResolvedBindings>(std::move(bindings));
        step.tables                = std::move(resolvedBindings.tables);
        step.uniforms              = std::move(resolvedBindings.uniforms);
        step.pushConstants         = pass.pushConstants;
        if (const auto *root = shader->GetRootSignature()) {
            step.pushConstantRootParam = root->GetPushConstantRootParam();
            step.pushConstantDwords    = root->GetPushConstantDwords();
        }
        return step;
    }

    D3D12CompileResult D3D12CompileState::Compile(std::shared_ptr<const FrozenFrameGraph> graph)
    {
        if (auto error = ValidateCapabilities())
            return std::move(*error);
        if (auto error = PrepareResources())
            return std::move(*error);
        for (auto index : analysis.livePasses) {
            auto error = std::visit([&](const auto &pass) { return CompilePass(index, pass); }, data.passes[index]);
            if (error)
                return std::move(*error);
        }
        return Finish(std::move(graph));
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const BufferCopyPass &copy)
    {
        D3D12EncodeTask task;
        task.logicalPass = index;
        task.profileCopy = !copy.profileLabel.empty();
        const auto src = copy.source.index, dst = copy.destination.index;
        if (const auto error = PrepareTransferBuffers(index, task))
            return *error;
        task.operation = D3D12BufferCopyStep{buffers[src]->GetNativeHandle(), buffers[dst]->GetNativeHandle(), copy.sourceOffset,
                                             copy.destinationOffset, copy.size};
        encoder->tasks.push_back(std::move(task));
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const BufferImageCopyPass &copy)
    {
        D3D12EncodeTask task;
        task.logicalPass  = index;
        task.profileCopy  = !copy.profileLabel.empty();
        const auto bi     = copy.buffer.index;
        const auto im     = copy.image.index;
        const bool upload = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
        if (!images[im]->GetDescriptor().usage.TestBit(upload ? ImageUsageFlagBit::TRANSFER_DST : ImageUsageFlagBit::TRANSFER_SRC))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        if (const auto error = PrepareTransferBuffers(index, task))
            return *error;
        D3D12ImageCopyStep step;
        step.buffer           = buffers[bi]->GetNativeHandle();
        step.image            = images[im]->GetNativeHandle();
        step.bufferOffset     = copy.region.bufferOffset;
        step.subresource      = copy.region.subRange.level + copy.region.subRange.baseLayer * data.images[im].descriptor.mipLevels;
        step.upload           = upload;
        const auto &imageDesc = data.images[im].descriptor;
        const bool  partial   = copy.region.imageExtent.width != std::max(1u, imageDesc.extent.width >> copy.region.subRange.level) ||
                             copy.region.imageExtent.height != std::max(1u, imageDesc.extent.height >> copy.region.subRange.level);
        const auto &range = analysis.passResourceUses[index].images.front().range;
        if (upload)
            ImageWriteBarrier(im, D3D12_RESOURCE_STATE_COPY_DEST, task, range, partial);
        else
            ImageBarrier(im, D3D12_RESOURCE_STATE_COPY_SOURCE, task.before, range, &task.beforeAliasing);
        const auto &region     = copy.region;
        const auto  texelBytes = GetImageFormatInfo(data.images[im].descriptor.format).blockSize;
        step.bufferRowPitch    = uint64_t(region.bufferRowLength ? region.bufferRowLength : region.imageExtent.width) * texelBytes;
        step.imageBox          = {static_cast<UINT>(region.imageOffset.x),
                                  static_cast<UINT>(region.imageOffset.y),
                                  0,
                                  static_cast<UINT>(region.imageOffset.x) + region.imageExtent.width,
                                  static_cast<UINT>(region.imageOffset.y) + region.imageExtent.height,
                                  1};
        auto desc              = step.image->GetDesc();
        desc.Width             = region.imageExtent.width;
        desc.Height            = region.imageExtent.height;
        desc.MipLevels = desc.DepthOrArraySize = 1;
        uint64_t bytes                         = 0;
        device.GetNativeHandle()->GetCopyableFootprints(&desc, 0, 1, 0, &step.footprint, &step.rows, &step.rowBytes, &bytes);
        if (!bytes || bytes == UINT64_MAX || !step.rows || !step.rowBytes || !step.footprint.Footprint.RowPitch)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 image copy has no valid native footprint"};
        step.direct = step.bufferOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0 &&
                      step.bufferRowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0 &&
                      step.bufferRowPitch <= std::numeric_limits<UINT>::max() && step.bufferRowPitch >= step.footprint.Footprint.RowPitch;
        if (step.direct) {
            const auto capacity = buffers[bi]->GetSize();
            if (step.bufferOffset > capacity || step.rowBytes > capacity - step.bufferOffset ||
                uint64_t{step.rows - 1} > (capacity - step.bufferOffset - step.rowBytes) / step.bufferRowPitch)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "DX12 direct image copy footprint exceeds its buffer"};
            step.footprint.Offset             = step.bufferOffset;
            step.footprint.Footprint.RowPitch = static_cast<UINT>(step.bufferRowPitch);
        } else {
            auto allocation = backend.AllocateCopyScratch(slot, bytes);
            if (auto *error = std::get_if<FrameError>(&allocation))
                return std::move(*error);
            auto &slice           = std::get<RhiRenderBackendBase::ScratchSlice>(allocation);
            step.scratch          = std::move(slice.buffer);
            step.footprint.Offset = slice.offset;
            task.before.push_back(Transition(static_cast<D3D12Buffer *>(step.scratch.Get())->GetNativeHandle(),
                                             scratchUsed ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COMMON,
                                             D3D12_RESOURCE_STATE_COPY_DEST));
            scratchUsed = true;
        }
        task.operation = std::move(step);
        encoder->tasks.push_back(std::move(task));
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const FrameComputePass &compute)
    {
        D3D12EncodeTask task;
        task.logicalPass = index;
        task.profileCopy = !compute.profileLabel.empty();
        if (const auto error = PrepareInputs(index, task))
            return *error;
        auto resolved = ResolveD3D12Compute(device, backend, slot, resolvedHandles, compute, buffers, images, *encoder, bindingGroups);
        if (auto *error = std::get_if<FrameError>(&resolved))
            return std::move(*error);
        task.operation = std::move(std::get<D3D12ComputeStep>(resolved));
        encoder->tasks.push_back(std::move(task));
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const FrameCustomPass &custom)
    {
        D3D12EncodeTask task;
        task.logicalPass = index;
        task.profileCopy = !custom.profileLabel.empty();
        D3D12CustomStep step;
        step.encoder = custom.encoder;
        if (const auto error = PrepareInputs(index, task))
            return *error;
        for (const auto &use : analysis.passResourceUses[index].buffers)
            step.buffers.push_back(buffers[use.range.buffer.index]);
        for (const auto &use : analysis.passResourceUses[index].images)
            step.images.push_back(images[use.image.index]);
        task.operation = std::move(step);
        encoder->tasks.push_back(std::move(task));
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const ClearImagePass &clear)
    {
        D3D12EncodeTask task;
        task.logicalPass    = index;
        task.profileCopy    = !clear.profileLabel.empty();
        auto       *image   = images[clear.image.index];
        const auto &desc    = image->GetDescriptor();
        const bool  isDepth = desc.format == PixelFormat::D32;
        if (isDepth ? !desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL) : !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        const auto                  physical  = plan->resources.imageBacking[clear.image.index];
        const D3D12_RESOURCE_STATES targetSt  = isDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        const auto                  increment = device.GetNativeHandle()->GetDescriptorHandleIncrementSize(
            isDepth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12ClearStep step;
        step.clears.reserve(static_cast<size_t>(clear.range.layers) * clear.range.levels);
        for (uint32_t layer = clear.range.baseLayer; layer < clear.range.baseLayer + clear.range.layers; ++layer) {
            for (uint32_t mip = clear.range.baseLevel; mip < clear.range.baseLevel + clear.range.levels; ++mip) {
                const uint32_t      subresource = layer * desc.mipLevels + mip;
                const ImageSubRange subRange{mip, 1, layer, 1, isDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT};
                ImageBarrier(clear.image.index, targetSt, task.before, subRange, &task.beforeAliasing);
                imageReady[physical][subresource] = true;
                D3D12_CPU_DESCRIPTOR_HANDLE handle{};
                if (isDepth) {
                    handle = nextDepth;
                    nextDepth.ptr += increment;
                    image->CreateDSV(handle, subRange, false);
                } else {
                    handle = nextTarget;
                    nextTarget.ptr += increment;
                    image->CreateRTV(handle, subRange);
                }
                step.clears.push_back({handle, isDepth, clear.color, clear.depth});
            }
        }
        task.operation = std::move(step);
        encoder->tasks.push_back(std::move(task));
        return {};
    }

    std::optional<FrameError> D3D12CompileState::PrepareRasterScope(const FrameRasterPass              &pass,
                                                                    const ResolvedRasterColors         &colors,
                                                                    Extent2D                            extent,
                                                                    D3D12EncodeTask                    &task,
                                                                    D3D12RasterScope                   &scope,
                                                                    std::optional<ReadOnlyDepthTarget> &outReadOnlyDepth)
    {
        const auto rtvIncrement = device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        scope.targetCount       = colors.count;
        for (uint32_t i = 0; i < colors.count; ++i) {
            const auto &att = colors.attachments[i];
            if (att.slot >= colors.count)
                return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 does not support sparse color attachment slots"};
            auto *image = images[att.image.index];
            if (!image->GetDescriptor().usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            const auto view     = std::get<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView(att.view, image->GetDescriptor()));
            const auto physical = plan->resources.imageBacking[att.image.index];
            ImageBarrier(att.image.index, D3D12_RESOURCE_STATE_RENDER_TARGET, task.before, view.range, &task.beforeAliasing);
            if (att.load == LoadOp::DONT_CARE && !imageReady[physical][view.subresource])
                task.initializeImages.push_back(
                    Transition(image->GetNativeHandle(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, view.subresource));
            imageReady[physical][view.subresource] = true;
            scope.targets[att.slot]                = nextTarget;
            nextTarget.ptr += rtvIncrement;
            image->CreateRTV(scope.targets[att.slot], {att.view.mip, 1, att.view.layer, 1, AspectFlagBit::COLOR_BIT});
            scope.loads[att.slot]  = att.load;
            scope.clears[att.slot] = att.clear;
        }
        scope.viewport = {0.f, 0.f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.f, 1.f};
        if (pass.depth) {
            auto *depth = images[pass.depth->image.index];
            if (!depth->GetDescriptor().usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            const auto depthView =
                std::get<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView(pass.depth->view, depth->GetDescriptor()));
            const auto depthPhysical = plan->resources.imageBacking[pass.depth->image.index];
            scope.depthReadOnly      = pass.depth->readOnly;
            if (pass.depth->readOnly) {
                outReadOnlyDepth = ReadOnlyDepthTarget{pass.depth->image.index, depthPhysical, depthView.subresource};
            } else {
                ImageBarrier(pass.depth->image.index, D3D12_RESOURCE_STATE_DEPTH_WRITE, task.before, depthView.range, &task.beforeAliasing);
                if (pass.depth->load == LoadOp::DONT_CARE && !imageReady[depthPhysical][depthView.subresource])
                    task.initializeImages.push_back(Transition(depth->GetNativeHandle(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                               D3D12_RESOURCE_STATE_DEPTH_WRITE, depthView.subresource));
                imageReady[depthPhysical][depthView.subresource] = true;
            }
            scope.depth = nextDepth;
            nextDepth.ptr += device.GetNativeHandle()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            depth->CreateDSV(scope.depth, {pass.depth->view.mip, 1, pass.depth->view.layer, 1, AspectFlagBit::DEPTH_BIT}, pass.depth->readOnly);
            scope.depthLoad  = pass.depth->load;
            scope.depthClear = pass.depth->clear;
        }
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompileRasterDraws(uint32_t                           index,
                                                                    const FrameRasterPass             &pass,
                                                                    const ResolvedRasterColors        &colors,
                                                                    SampleCount                        sampleCount,
                                                                    std::optional<ReadOnlyDepthTarget> readOnlyDepth,
                                                                    D3D12EncodeTask                   &task,
                                                                    D3D12RasterScope                  &scope)
    {
        if (auto error = PrepareInputs(index, task, readOnlyDepth))
            return error;
        auto less = [](const RasterDraw *a, const RasterDraw *b) { return RasterPipelineLess(*a, *b); };
        std::map<const RasterDraw *, CounterPtr<D3D12GraphicsPipeline>, decltype(less)> pipelines(less);
        for (const auto &draw : pass.draws) {
            Shader *rawShader = resolvedHandles.FindShader(draw.shader);
            if (!rawShader || rawShader->GetDevice() != &device)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            auto *shader = static_cast<D3D12Shader *>(rawShader);
            if (!shader->IsGraphics())
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            for (uint32_t i = 0; i < colors.count; ++i) {
                const auto &blend = ResolveDrawBlendState(draw, i);
                if (blend.srcColor >= BlendFactor::SRC1_COLOR || blend.dstColor >= BlendFactor::SRC1_COLOR ||
                    blend.srcAlpha >= BlendFactor::SRC1_COLOR || blend.dstAlpha >= BlendFactor::SRC1_COLOR)
                    return FrameError{FrameErrorCode::UNSUPPORTED};
            }
            auto                         state = RasterPipelineState(draw, colors.count);
            GraphicsPipeline::Descriptor desc;
            desc.state                    = &state;
            desc.shader                   = shader;
            desc.format.sampleCount       = sampleCount;
            state.multiSample.sampleCount = sampleCount;
            desc.format.numColors         = colors.count;
            for (uint32_t i = 0; i < colors.count; ++i) {
                const uint32_t slot   = colors.attachments[i].slot;
                desc.format.colors[slot] = images[colors.attachments[i].image.index]->GetPixelFormat();
                state.blendStates[slot]  = ResolveDrawBlendState(draw, i);
            }
            desc.format.depthStencil = pass.depth ? PixelFormat::D32 : PixelFormat::UNDEFINED;
            auto &pipeline           = pipelines[&draw];
            if (!pipeline) {
                auto cached = device.GetFramePipelineCache().Acquire(
                    FramePipelineKey{draw, desc.format, slot.epoch, 0, 0, false, state.blendStates},
                    [&]() -> std::variant<FrameError, CounterPtr<GraphicsPipeline>> {
                        CounterPtr<D3D12GraphicsPipeline> created(new D3D12GraphicsPipeline(device));
                        if (!created->Init(desc))
                            return CompileError(created->GetCreateResult());
                        return CounterPtr<GraphicsPipeline>(created.Get());
                    });
                if (auto *error = std::get_if<FrameError>(&cached))
                    return std::move(*error);
                pipeline.Reset(static_cast<D3D12GraphicsPipeline *>(std::get<CounterPtr<GraphicsPipeline>>(cached).Get()));
            }
            const auto &rect = draw.scissor;
            D3D12_RECT  scissor{rect.offset.x, rect.offset.y, rect.offset.x + static_cast<LONG>(rect.extent.width),
                               rect.offset.y + static_cast<LONG>(rect.extent.height)};
            if (!rect.extent.width || !rect.extent.height)
                scissor = {0, 0, static_cast<LONG>(scope.viewport.Width), static_cast<LONG>(scope.viewport.Height)};
            scope.draws.push_back({pipeline, draw.command, scissor});
            auto &native = scope.draws.back();
            for (const auto &stream : draw.vertices) {
                if (stream.range.size > std::numeric_limits<UINT>::max())
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Vertex buffer view size exceeds 32-bit DX12 limit"};
                native.vertices.push_back({buffers[stream.range.buffer.index]->GetNativeHandle()->GetGPUVirtualAddress() + stream.range.offset,
                                           static_cast<UINT>(stream.range.size), stream.stride});
            }
            if (draw.indexed) {
                if (draw.indexed->range.size > std::numeric_limits<UINT>::max())
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Index buffer view size exceeds 32-bit DX12 limit"};
                native.index   = {buffers[draw.indexed->range.buffer.index]->GetNativeHandle()->GetGPUVirtualAddress() + draw.indexed->range.offset,
                                  static_cast<UINT>(draw.indexed->range.size),
                                draw.indexed->type == IndexType::U16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
                native.indexed = draw.indexed->command;
            }
            if (draw.indirect) {
                if (draw.indirect->drawCount > 1 && !device.GetFeature().multiDrawIndirect)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 device does not support multi-draw indirect"};
                if (!device.GetFeature().firstInstanceIndirect)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "DX12 device does not support indirect first instance"};
                const auto layout = ResolveIndirectArgumentLayout(draw.indexed ? IndirectCommandKind::DRAW_INDEXED : IndirectCommandKind::DRAW,
                                                                  draw.indirect->drawCount, draw.indirect->stride);
                if (const auto *error = std::get_if<FrameError>(&layout))
                    return *error;
                native.indirect = buffers[draw.indirect->arguments.buffer.index]->GetNativeHandle();
                auto signature  = device.GetIndirectSignature(draw.indexed ? IndirectCommandKind::DRAW_INDEXED : IndirectCommandKind::DRAW,
                                                             std::get<IndirectArgumentLayout>(layout).stride);
                if (const auto *error = std::get_if<FrameError>(&signature))
                    return *error;
                native.indirectSignature = std::get<ComPtr<ID3D12CommandSignature>>(std::move(signature));
                native.indirectOffset    = draw.indirect->arguments.offset;
                native.indirectDrawCount = draw.indirect->drawCount;
            }
            if (auto error = CompileRasterBindings(draw, shader, native))
                return error;
            native.pushConstants = draw.pushConstants;
            if (const auto *root = shader->GetRootSignature()) {
                native.pushConstantRootParam = root->GetPushConstantRootParam();
                native.pushConstantDwords    = root->GetPushConstantDwords();
            }
        }
        return {};
    }

    std::optional<FrameError> D3D12CompileState::CompilePass(uint32_t index, const FrameRasterPass &pass)
    {
        D3D12EncodeTask task;
        task.logicalPass          = index;
        const auto resolvedColors = ResolveColorAttachments(pass);
        if (const auto *error = std::get_if<FrameError>(&resolvedColors))
            return *error;
        const auto &colors   = std::get<ResolvedRasterColors>(resolvedColors);
        const bool  hasColor = colors.count > 0;
        auto       *refImage = images[hasColor ? colors.attachments[0].image.index : pass.depth->image.index];
        const auto  refView  = std::get<ResolvedRasterAttachmentView>(
            ResolveRasterAttachmentView(hasColor ? colors.attachments[0].view : pass.depth->view, refImage->GetDescriptor()));
        D3D12RasterScope                   scope;
        std::optional<ReadOnlyDepthTarget> readOnlyDepth;
        if (auto error = PrepareRasterScope(pass, colors, refView.extent, task, scope, readOnlyDepth))
            return error;
        if (auto error = CompileRasterDraws(index, pass, colors, refImage->GetDescriptor().samples, readOnlyDepth, task, scope))
            return error;
        const auto scopeIndex    = static_cast<uint32_t>(encoder->scopes.size());
        const auto count         = static_cast<uint32_t>(scope.draws.size());
        const auto workers       = backend.GetPlannedParallelWorkers();
        const auto maxRecordings = backend.GetMaxRecordings();
        const auto chunkSize     = (workers <= 1 || plan->coordinatorOnly || maxRecordings <= 1 || count <= kMinDrawsPerParallelChunk)
                                       ? count
                                       : AdaptiveDrawChunkSize(count, workers, maxRecordings);
        encoder->scopes.push_back(std::move(scope));
        for (uint32_t first = 0;;) {
            const uint32_t drawCount = chunkSize ? std::min(chunkSize, count - first) : 0u;
            task.operation           = D3D12RasterFragment{scopeIndex, first, drawCount};
            encoder->tasks.push_back(std::move(task));
            if (count - first <= drawCount)
                break;
            first += drawCount;
            task             = {};
            task.logicalPass = index;
        }
        for (uint32_t i = 0; i < colors.count; ++i) {
            const auto &att = colors.attachments[i];
            if (!att.resolve)
                continue;
            const auto &resolve    = *att.resolve;
            auto       *srcImage   = images[att.image.index];
            const auto  srcView    = std::get<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView(att.view, srcImage->GetDescriptor()));
            const auto  targetView = std::get<ResolvedRasterAttachmentView>(
                ResolveRasterAttachmentView(resolve.view, images[resolve.image.index]->GetDescriptor()));
            D3D12EncodeTask resolveTask;
            resolveTask.logicalPass = index;
            ImageBarrier(att.image.index, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, resolveTask.before, srcView.range, &resolveTask.beforeAliasing);
            ImageWriteBarrier(resolve.image.index, D3D12_RESOURCE_STATE_RESOLVE_DEST, resolveTask, targetView.range, true);
            resolveTask.operation = D3D12ColorResolveStep{srcImage->GetNativeHandle(), images[resolve.image.index]->GetNativeHandle(),
                                                          srcView.subresource, targetView.subresource,
                                                          FromPixelFormat(data.images[att.image.index].descriptor.format)};
            encoder->tasks.push_back(std::move(resolveTask));
        }
        if (pass.depth && pass.depth->resolve) {
            const auto &depth      = *pass.depth;
            const auto &resolve    = *depth.resolve;
            const auto  sourceView =
                std::get<ResolvedRasterAttachmentView>(ResolveRasterAttachmentView(depth.view, images[depth.image.index]->GetDescriptor()));
            const auto targetView = std::get<ResolvedRasterAttachmentView>(
                ResolveRasterAttachmentView(resolve.view, images[resolve.image.index]->GetDescriptor()));
            D3D12EncodeTask resolveTask;
            resolveTask.logicalPass = index;
            ImageBarrier(depth.image.index, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, resolveTask.before, sourceView.range, &resolveTask.beforeAliasing);
            ImageWriteBarrier(resolve.image.index, D3D12_RESOURCE_STATE_RESOLVE_DEST, resolveTask, targetView.range, true);
            resolveTask.operation = D3D12DepthResolveStep{
                {images[depth.image.index]->GetNativeHandle(), images[resolve.image.index]->GetNativeHandle(), sourceView.subresource,
                 targetView.subresource, DXGI_FORMAT_D32_FLOAT},
                resolve.mode == DepthResolveMode::MINIMUM ? D3D12_RESOLVE_MODE_MIN : D3D12_RESOLVE_MODE_MAX};
            encoder->tasks.push_back(std::move(resolveTask));
        }
        encoder->tasks.back().profileEnd = true;
        return {};
    }

    D3D12CompileResult D3D12CompileState::Finish(std::shared_ptr<const FrozenFrameGraph> graph)
    {
        std::vector<D3D12_RESOURCE_BARRIER> final;
        for (auto i : analysis.usedBuffers)
            if (plan->resources.bufferBacking[i] == i && !data.buffers[i].transient)
                BufferBarrier(i, BufferState(data.buffers[i].final), final);
        for (auto i : analysis.usedImages)
            if (plan->resources.imageBacking[i] == i) {
                if (data.images[i].transient) {
                    auto &pending = plan->resources.pendingImageNativeStates[i];
                    pending.resize(imageStates[i].size());
                    for (size_t s = 0; s < imageStates[i].size(); ++s)
                        pending[s] = static_cast<uint32_t>(imageStates[i][s]);
                    continue;
                }
                const auto &desc = data.images[i].descriptor;
                for (uint32_t layer = 0; layer < desc.arrayLayers; ++layer)
                    for (uint32_t mip = 0; mip < desc.mipLevels; ++mip)
                        ImageBarrier(i, ImageState(data.images[i].final.At(layer * desc.mipLevels + mip)), final, {mip, 1, layer, 1});
            }
        if (encoder->tasks.empty()) {
            if (final.empty())
                return FrameNoWork{};
            encoder->tasks.emplace_back();
            encoder->tasks.back().logicalPass = UINT32_MAX;
        }
        encoder->tasks.back().after = std::move(final);
        const auto totalTasks       = static_cast<uint32_t>(encoder->tasks.size());
        const auto workers          = backend.GetPlannedParallelWorkers();
        const auto maxRecordings    = backend.GetMaxRecordings();
        const auto taskWeight       = [](const D3D12EncodeTask &task) noexcept -> uint32_t {
            if (const auto *raster = std::get_if<D3D12RasterFragment>(&task.operation))
                return std::max<uint32_t>(1u, raster->drawCount);
            if (std::holds_alternative<D3D12ComputeStep>(task.operation))
                return 2u;
            return 1u;
        };
        uint64_t totalParallelWeight = 0;
        uint32_t customTaskCount     = 0;
        for (const auto &t : encoder->tasks) {
            if (std::holds_alternative<D3D12CustomStep>(t.operation))
                ++customTaskCount;
            else
                totalParallelWeight += taskWeight(t);
        }
        const uint32_t nonCustomTasks = totalTasks - customTaskCount;
        const bool     allowParallel  = workers > 1 && maxRecordings > 1 && nonCustomTasks > 1 &&
                                       totalParallelWeight >= kMinDrawsPerParallelChunk && customTaskCount + 2 <= maxRecordings;
        if (!allowParallel) {
            encoder->batches.push_back({0, totalTasks, true});
            plan->coordinatorOnly = customTaskCount > 0;
        } else {
            const uint32_t maxParallelBatches = std::min<uint32_t>({nonCustomTasks, maxRecordings - customTaskCount, workers * 2});
            struct Segment {
                uint32_t start    = 0;
                uint32_t count    = 0;
                bool     isCustom = false;
                uint64_t weight   = 0;
            };
            std::vector<Segment> segments;
            for (uint32_t i = 0; i < totalTasks;) {
                if (std::holds_alternative<D3D12CustomStep>(encoder->tasks[i].operation)) {
                    segments.push_back({i, 1, true, 0});
                    ++i;
                    continue;
                }
                const uint32_t start  = i;
                uint64_t       weight = 0;
                while (i < totalTasks && !std::holds_alternative<D3D12CustomStep>(encoder->tasks[i].operation)) {
                    weight += taskWeight(encoder->tasks[i]);
                    ++i;
                }
                segments.push_back({start, i - start, false, weight});
            }
            uint32_t parallelSegCount = 0;
            for (const auto &seg : segments)
                if (!seg.isCustom)
                    ++parallelSegCount;
            uint32_t remainingParallelBudget = maxParallelBatches;
            uint64_t remainingParallelWeight = totalParallelWeight;
            uint32_t remainingParallelSegs   = parallelSegCount;
            for (const auto &seg : segments) {
                if (seg.isCustom) {
                    encoder->batches.push_back({seg.start, seg.count, true});
                    continue;
                }
                --remainingParallelSegs;
                const uint32_t minForRest = remainingParallelSegs;
                const uint32_t avail      = remainingParallelBudget > minForRest ? remainingParallelBudget - minForRest : 1u;
                uint32_t       segBatches = 1u;
                if (remainingParallelWeight > 0) {
                    segBatches = static_cast<uint32_t>(
                        std::max<uint64_t>(1u, (seg.weight * remainingParallelBudget + remainingParallelWeight - 1) / remainingParallelWeight));
                }
                segBatches            = std::clamp<uint32_t>(segBatches, 1u, std::min<uint32_t>(seg.count, avail));
                uint32_t       cursor = seg.start;
                const uint32_t segEnd = seg.start + seg.count;
                uint64_t segRemWeight = seg.weight;
                uint32_t segRemBatch  = segBatches;
                while (cursor < segEnd) {
                    const uint32_t start = cursor;
                    if (segRemBatch <= 1) {
                        encoder->batches.push_back({start, segEnd - start, false});
                        break;
                    }
                    const uint64_t target = (segRemWeight + segRemBatch - 1) / segRemBatch;
                    uint64_t       weight = 0;
                    while (cursor < segEnd) {
                        const uint32_t w          = taskWeight(encoder->tasks[cursor]);
                        const uint32_t tasksAfter = segEnd - (cursor + 1);
                        if (cursor > start && weight >= target)
                            break;
                        if (cursor > start && weight + w > target && (weight + w - target) > (target - weight))
                            break;
                        weight += w;
                        ++cursor;
                        if (tasksAfter == segRemBatch - 1)
                            break;
                    }
                    encoder->batches.push_back({start, cursor - start, false});
                    segRemWeight -= weight;
                    --segRemBatch;
                }
                remainingParallelBudget = remainingParallelBudget > segBatches ? remainingParallelBudget - segBatches : 0u;
                remainingParallelWeight = remainingParallelWeight > seg.weight ? remainingParallelWeight - seg.weight : 0u;
            }
            uint32_t parallelBatchCount = 0;
            for (const auto &b : encoder->batches)
                if (!b.coordinatorOnly)
                    ++parallelBatchCount;
            if (parallelBatchCount <= 1) {
                encoder->batches.clear();
                encoder->batches.push_back({0, totalTasks, true});
                plan->coordinatorOnly = customTaskCount > 0;
            }
        }
        plan->graph = std::move(graph);
        return std::move(plan);
    }
} // namespace sky::aurora::d3d12_rdg
