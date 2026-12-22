#include "D3D12GraphInternal.h"

#include <D3D12CommandPool.h>
#include <array>
#include <rdg/D3D12DeviceFrameContext.h>

namespace sky::aurora {
    namespace {
        constexpr uint32_t kMaxCachedRootParams = 64u;

        struct D3D12CommandListState {
            bool                                      heapsBound   = false;
            uint32_t                                  rasterScope  = UINT32_MAX;
            ID3D12PipelineState                      *pipeline     = nullptr;
            ID3D12RootSignature                      *graphicsRoot = nullptr;
            ID3D12RootSignature                      *computeRoot  = nullptr;
            bool                                      topologySet  = false;
            bool                                      hasScissor   = false;
            D3D12_RECT                                boundScissor{};
            std::array<uint64_t, kMaxCachedRootParams> graphicsTables{};
            std::array<uint64_t, kMaxCachedRootParams> graphicsCbvs{};
            const D3D12_VERTEX_BUFFER_VIEW            *boundVertices    = nullptr;
            size_t                                     boundVertexCount = 0;
            D3D12_INDEX_BUFFER_VIEW                    boundIndex{};

            void ResetGraphicsRootBindings() noexcept
            {
                graphicsTables.fill(0ull);
                graphicsCbvs.fill(0ull);
            }
        };

        std::optional<FrameError> EncodeD3D12Task(const D3D12FrameEncoder    &encoder,
                                                  const D3D12Functions       &fn,
                                                  D3D12CommandBuffer         *rhi,
                                                  ID3D12GraphicsCommandList  *command,
                                                  uint32_t                    index,
                                                  ID3D12GraphicsCommandList1 *extended,
                                                  D3D12CommandListState      &listState) noexcept
        {
            const auto &task      = encoder.tasks[index];
            auto        bindHeaps = [&]() {
                if (listState.heapsBound)
                    return;
                ID3D12DescriptorHeap *heaps[2]{};
                uint32_t              heapCount = 0;
                if (encoder.resources)
                    heaps[heapCount++] = encoder.resources.Get();
                if (encoder.samplers)
                    heaps[heapCount++] = encoder.samplers.Get();
                if (heapCount)
                    command->SetDescriptorHeaps(heapCount, heaps);
                listState.heapsBound = true;
            };
            if (encoder.profileHeap && index == 0)
                command->EndQuery(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
            if (!task.beforeAliasing.empty())
                command->ResourceBarrier(static_cast<UINT>(task.beforeAliasing.size()), task.beforeAliasing.data());
            if (!task.before.empty())
                command->ResourceBarrier(static_cast<UINT>(task.before.size()), task.before.data());
            if (!task.initializeImages.empty()) {
                std::vector<D3D12_RESOURCE_BARRIER> transitions;
                transitions.reserve(task.initializeImages.size());
                for (const auto &init : task.initializeImages) {
                    const auto                &transition = init.Transition;
                    const D3D12_DISCARD_REGION region{0, nullptr, transition.Subresource, 1};
                    command->DiscardResource(transition.pResource, &region);
                    if (transition.StateBefore != transition.StateAfter)
                        transitions.push_back(init);
                }
                if (!transitions.empty())
                    command->ResourceBarrier(static_cast<UINT>(transitions.size()), transitions.data());
            }
            if (encoder.profileHeap && task.profileCopy)
                command->EndQuery(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 2 + 2 * task.logicalPass);
            if (const auto *copy = std::get_if<D3D12BufferCopyStep>(&task.operation))
                command->CopyBufferRegion(copy->destination, copy->destinationOffset, copy->source, copy->sourceOffset, copy->size);
            else if (const auto *copy = std::get_if<D3D12ImageCopyStep>(&task.operation)) {
                auto                       *scratch = copy->scratch ? static_cast<D3D12Buffer *>(copy->scratch.Get())->GetNativeHandle() : nullptr;
                D3D12_TEXTURE_COPY_LOCATION texture{}, buffer{};
                texture.pResource        = copy->image;
                texture.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                texture.SubresourceIndex = copy->subresource;
                buffer.pResource         = copy->direct ? copy->buffer : scratch;
                buffer.Type              = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                buffer.PlacedFootprint   = copy->footprint;
                if (copy->upload && !copy->direct)
                    for (uint32_t row = 0; row < copy->rows; ++row)
                        command->CopyBufferRegion(scratch, copy->footprint.Offset + uint64_t{row} * copy->footprint.Footprint.RowPitch, copy->buffer,
                                                  copy->bufferOffset + row * copy->bufferRowPitch, copy->rowBytes);
                if (!copy->upload)
                    command->CopyTextureRegion(&buffer, 0, 0, 0, &texture, &copy->imageBox);
                if (!copy->direct) {
                    const auto barrier = d3d12_rdg::Transition(scratch, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    command->ResourceBarrier(1, &barrier);
                }
                if (copy->upload)
                    command->CopyTextureRegion(&texture, copy->imageBox.left, copy->imageBox.top, 0, &buffer, nullptr);
                else if (!copy->direct)
                    for (uint32_t row = 0; row < copy->rows; ++row)
                        command->CopyBufferRegion(copy->buffer, copy->bufferOffset + row * copy->bufferRowPitch, scratch,
                                                  copy->footprint.Offset + uint64_t{row} * copy->footprint.Footprint.RowPitch, copy->rowBytes);
            } else if (const auto *clear = std::get_if<D3D12ClearStep>(&task.operation)) {
                for (const auto &sub : clear->clears) {
                    if (sub.isDepth)
                        command->ClearDepthStencilView(sub.handle, D3D12_CLEAR_FLAG_DEPTH, sub.depth, 0, 0, nullptr);
                    else
                        command->ClearRenderTargetView(sub.handle, sub.color.color.float32, 0, nullptr);
                }
            } else if (const auto *resolve = std::get_if<D3D12ColorResolveStep>(&task.operation)) {
                command->ResolveSubresource(resolve->destination, resolve->destinationSubresource, resolve->source, resolve->sourceSubresource,
                                            resolve->format);
            } else if (const auto *resolve = std::get_if<D3D12DepthResolveStep>(&task.operation)) {
                extended->ResolveSubresourceRegion(resolve->destination, resolve->destinationSubresource, 0, 0, resolve->source,
                                                   resolve->sourceSubresource, nullptr, DXGI_FORMAT_D32_FLOAT, resolve->mode);
            } else if (const auto *compute = std::get_if<D3D12ComputeStep>(&task.operation)) {
                bindHeaps();
                auto *pso = compute->pipeline->GetNativeHandle();
                if (pso != listState.pipeline) {
                    command->SetPipelineState(pso);
                    listState.pipeline = pso;
                }
                auto *root = compute->pipeline->GetRootSignature()->GetNativeHandle();
                if (root != listState.computeRoot) {
                    command->SetComputeRootSignature(root);
                    listState.computeRoot = root;
                }
                for (const auto &table : compute->tables)
                    command->SetComputeRootDescriptorTable(table.root, table.descriptor);
                for (const auto &binding : compute->uniforms) {
                    if (binding.category == ShaderNativeCategory::SRV)
                        command->SetComputeRootShaderResourceView(binding.root, binding.address);
                    else if (binding.category == ShaderNativeCategory::UAV)
                        command->SetComputeRootUnorderedAccessView(binding.root, binding.address);
                    else
                        command->SetComputeRootConstantBufferView(binding.root, binding.address);
                }
                if (compute->pushConstantRootParam != INVALID_INDEX && compute->pushConstantDwords > 0) {
                    command->SetComputeRoot32BitConstants(compute->pushConstantRootParam, compute->pushConstantDwords,
                                                          compute->pushConstants.data.data(), 0u);
                }
                if (compute->indirect)
                    command->ExecuteIndirect(compute->indirectSignature.Get(), 1, compute->indirect, compute->indirectOffset, nullptr, 0);
                else
                    command->Dispatch(compute->groupsX, compute->groupsY, compute->groupsZ);
            } else if (const auto *custom = std::get_if<D3D12CustomStep>(&task.operation)) {
                if (!rhi)
                    return FrameError{FrameErrorCode::INVALID_STATE, "Custom pass requires coordinator encoding"};
                FrameCustomPassContext context{*rhi, std::span<Image *const>(custom->images), std::span<Buffer *const>(custom->buffers)};
                auto                   result = custom->encoder->Encode(context);
                listState                     = {};
                if (auto *error = std::get_if<FrameError>(&result))
                    return std::move(*error);
            } else if (const auto *raster = std::get_if<D3D12RasterFragment>(&task.operation)) {
                const auto &fragment = *raster;
                const auto &scope    = encoder.scopes[fragment.scope];
                if (encoder.profileHeap && !fragment.firstDraw)
                    command->EndQuery(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 2 + 2 * task.logicalPass);
                if (listState.rasterScope != fragment.scope) {
                    command->OMSetRenderTargets(scope.targetCount, scope.targetCount ? scope.targets.data() : nullptr, FALSE,
                                                scope.depth.ptr ? &scope.depth : nullptr);
                    command->RSSetViewports(1, &scope.viewport);
                    listState.rasterScope = fragment.scope;
                }
                if (!fragment.firstDraw) {
                    for (uint32_t i = 0; i < scope.targetCount; ++i)
                        if (scope.loads[i] == LoadOp::CLEAR)
                            command->ClearRenderTargetView(scope.targets[i], scope.clears[i].color.float32, 0, nullptr);
                    if (scope.depth.ptr && !scope.depthReadOnly && scope.depthLoad == LoadOp::CLEAR)
                        command->ClearDepthStencilView(scope.depth, D3D12_CLEAR_FLAG_DEPTH, scope.depthClear, 0, 0, nullptr);
                }
                bindHeaps();
                if (!listState.topologySet) {
                    command->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    listState.topologySet = true;
                }
                for (uint32_t i = fragment.firstDraw; i < fragment.firstDraw + fragment.drawCount; ++i) {
                    const auto &draw = scope.draws[i];
                    auto       *pso  = draw.pipeline->GetNativeHandle();
                    if (pso != listState.pipeline) {
                        command->SetPipelineState(pso);
                        listState.pipeline = pso;
                    }
                    auto *root = draw.pipeline->GetRootSignature()->GetNativeHandle();
                    if (root != listState.graphicsRoot) {
                        command->SetGraphicsRootSignature(root);
                        listState.graphicsRoot = root;
                        listState.ResetGraphicsRootBindings();
                    }
                    if (!listState.hasScissor || draw.scissor.left != listState.boundScissor.left || draw.scissor.top != listState.boundScissor.top ||
                        draw.scissor.right != listState.boundScissor.right || draw.scissor.bottom != listState.boundScissor.bottom) {
                        command->RSSetScissorRects(1, &draw.scissor);
                        listState.boundScissor = draw.scissor;
                        listState.hasScissor   = true;
                    }
                    for (const auto &table : draw.tables) {
                        if (table.root >= kMaxCachedRootParams || listState.graphicsTables[table.root] != table.descriptor.ptr) {
                            command->SetGraphicsRootDescriptorTable(table.root, table.descriptor);
                            if (table.root < kMaxCachedRootParams)
                                listState.graphicsTables[table.root] = table.descriptor.ptr;
                        }
                    }
                    for (const auto &binding : draw.uniforms) {
                        if (binding.root >= kMaxCachedRootParams || listState.graphicsCbvs[binding.root] != binding.address) {
                            command->SetGraphicsRootConstantBufferView(binding.root, binding.address);
                            if (binding.root < kMaxCachedRootParams)
                                listState.graphicsCbvs[binding.root] = binding.address;
                        }
                    }
                    if (draw.pushConstantRootParam != INVALID_INDEX && draw.pushConstantDwords > 0) {
                        command->SetGraphicsRoot32BitConstants(draw.pushConstantRootParam, draw.pushConstantDwords, draw.pushConstants.data.data(), 0u);
                    }
                    if (!draw.vertices.empty()) {
                        bool sameVertices = draw.vertices.size() == listState.boundVertexCount && listState.boundVertices != nullptr;
                        for (size_t vi = 0; sameVertices && vi < listState.boundVertexCount; ++vi) {
                            const auto &a = listState.boundVertices[vi];
                            const auto &b = draw.vertices[vi];
                            if (a.BufferLocation != b.BufferLocation || a.SizeInBytes != b.SizeInBytes || a.StrideInBytes != b.StrideInBytes)
                                sameVertices = false;
                        }
                        if (!sameVertices) {
                            command->IASetVertexBuffers(0, static_cast<UINT>(draw.vertices.size()), draw.vertices.data());
                            listState.boundVertices    = draw.vertices.data();
                            listState.boundVertexCount = draw.vertices.size();
                        }
                    }
                    if (draw.index.BufferLocation) {
                        if (draw.index.BufferLocation != listState.boundIndex.BufferLocation ||
                            draw.index.SizeInBytes != listState.boundIndex.SizeInBytes || draw.index.Format != listState.boundIndex.Format) {
                            command->IASetIndexBuffer(&draw.index);
                            listState.boundIndex = draw.index;
                        }
                    }
                    if (draw.indirect) {
                        command->ExecuteIndirect(draw.indirectSignature.Get(), draw.indirectDrawCount, draw.indirect, draw.indirectOffset, nullptr, 0);
                    } else if (draw.index.BufferLocation) {
                        command->DrawIndexedInstanced(draw.indexed.indexCount, draw.indexed.instanceCount, draw.indexed.firstIndex,
                                                      draw.indexed.vertexOffset, draw.indexed.firstInstance);
                    } else {
                        fn.draw(command, draw.command.vertexCount, draw.command.instanceCount, draw.command.firstVertex, draw.command.firstInstance);
                    }
                }
            }
            if (encoder.profileHeap && (task.profileEnd || task.profileCopy))
                command->EndQuery(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 3 + 2 * task.logicalPass);
            if (!task.after.empty())
                command->ResourceBarrier(static_cast<UINT>(task.after.size()), task.after.data());
            if (encoder.profileHeap && index + 1 == encoder.tasks.size()) {
                command->EndQuery(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
                command->ResolveQueryData(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, encoder.profileReadback, 0);
                for (const auto pass : encoder.profilePasses)
                    command->ResolveQueryData(encoder.profileHeap, D3D12_QUERY_TYPE_TIMESTAMP, 2 + 2 * pass, 2, encoder.profileReadback,
                                              (2ull + 2ull * pass) * sizeof(uint64_t));
            }
            return {};
        }
    } // namespace

    void D3D12FrameEncoder::EncodeParallelBatch(const D3D12Functions       &fn,
                                                ID3D12GraphicsCommandList  *command,
                                                ID3D12GraphicsCommandList1 *extended,
                                                const D3D12RecordBatch     &batch) const noexcept
    {
        D3D12CommandListState listState;
        for (uint32_t i = batch.firstTask; i < batch.firstTask + batch.taskCount; ++i)
            (void)EncodeD3D12Task(*this, fn, nullptr, command, i, extended, listState);
    }

    std::optional<FrameError> D3D12FrameEncoder::EncodeCoordinatorBatch(const D3D12Functions       &fn,
                                                                        D3D12CommandBuffer         &rhi,
                                                                        ID3D12GraphicsCommandList  *command,
                                                                        ID3D12GraphicsCommandList1 *extended,
                                                                        const D3D12RecordBatch     &batch) const noexcept
    {
        D3D12CommandListState listState;
        for (uint32_t i = batch.firstTask; i < batch.firstTask + batch.taskCount; ++i)
            if (auto error = EncodeD3D12Task(*this, fn, &rhi, command, i, extended, listState))
                return error;
        return {};
    }

    std::optional<FrameError> D3D12FrameEncoder::EncodeSerial(const D3D12Functions       &fn,
                                                              D3D12CommandBuffer         &rhi,
                                                              ID3D12GraphicsCommandList  *command,
                                                              ID3D12GraphicsCommandList1 *extended) const noexcept
    {
        D3D12CommandListState listState;
        for (uint32_t i = 0; i < tasks.size(); ++i)
            if (auto error = EncodeD3D12Task(*this, fn, &rhi, command, i, extended, listState))
                return error;
        return {};
    }
} // namespace sky::aurora
