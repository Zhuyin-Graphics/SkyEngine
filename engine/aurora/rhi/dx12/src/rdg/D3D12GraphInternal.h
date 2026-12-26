#pragma once

#include "D3D12FrameCompiler.h"
#include "D3D12FrameContext.h"

#include <D3D12Buffer.h>
#include <D3D12Conversion.h>
#include <D3D12Device.h>
#include <D3D12Image.h>
#include <D3D12ShaderFunction.h>
#include <aurora/rdg/FrameBindings.h>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace sky::aurora {
    namespace d3d12_rdg {
        inline D3D12_RESOURCE_BARRIER Transition(ID3D12Resource       *resource,
                                                 D3D12_RESOURCE_STATES before,
                                                 D3D12_RESOURCE_STATES after,
                                                 uint32_t              subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) noexcept
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type       = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {resource, subresource, before, after};
            return barrier;
        }

        inline D3D12_RESOURCE_STATES BufferState(CopyBufferState state) noexcept
        {
            switch (state) {
            case CopyBufferState::HOST_WRITE: return D3D12_RESOURCE_STATE_GENERIC_READ;
            case CopyBufferState::COPY_SOURCE: return D3D12_RESOURCE_STATE_COPY_SOURCE;
            case CopyBufferState::RASTER_READ:
                return D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER |
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            case CopyBufferState::SHADER_READ:
                return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            case CopyBufferState::UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            case CopyBufferState::HOST_READ:
            case CopyBufferState::COPY_DESTINATION: return D3D12_RESOURCE_STATE_COPY_DEST;
            default: return D3D12_RESOURCE_STATE_COMMON;
            }
        }

        inline D3D12_RESOURCE_STATES ImageState(ImageLayout state) noexcept
        {
            switch (state) {
            case ImageLayout::SHADER_READ_ONLY:
                return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            case ImageLayout::COLOR_ATTACHMENT: return D3D12_RESOURCE_STATE_RENDER_TARGET;
            case ImageLayout::DEPTH_STENCIL_ATTACHMENT: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
            case ImageLayout::DEPTH_STENCIL_READ_ONLY: return D3D12_RESOURCE_STATE_DEPTH_READ;
            case ImageLayout::TRANSFER_SRC: return D3D12_RESOURCE_STATE_COPY_SOURCE;
            case ImageLayout::TRANSFER_DST: return D3D12_RESOURCE_STATE_COPY_DEST;
            default: return D3D12_RESOURCE_STATE_COMMON;
            }
        }

        inline bool SupportedBoundary(const FrameGraphBuffer &buffer, D3D12_HEAP_TYPE heap) noexcept
        {
            auto supported = [heap](CopyBufferState state) {
                if (heap == D3D12_HEAP_TYPE_UPLOAD)
                    return state == CopyBufferState::HOST_WRITE || state == CopyBufferState::COPY_SOURCE || state == CopyBufferState::COMMON ||
                           state == CopyBufferState::RASTER_READ || state == CopyBufferState::SHADER_READ;
                if (heap == D3D12_HEAP_TYPE_READBACK)
                    return state == CopyBufferState::HOST_READ || state == CopyBufferState::COPY_DESTINATION;
                return state == CopyBufferState::COMMON || state == CopyBufferState::COPY_SOURCE || state == CopyBufferState::COPY_DESTINATION ||
                       state == CopyBufferState::RASTER_READ || state == CopyBufferState::SHADER_READ || state == CopyBufferState::UNORDERED_ACCESS;
            };
            return supported(buffer.initial) && supported(buffer.final);
        }

        inline bool SupportedImageBoundary(ImageLayout layout) noexcept
        {
            return layout == ImageLayout::SHADER_READ_ONLY || layout == ImageLayout::GENERAL || layout == ImageLayout::UNDEFINED ||
                   layout == ImageLayout::COLOR_ATTACHMENT || layout == ImageLayout::TRANSFER_SRC || layout == ImageLayout::TRANSFER_DST ||
                   layout == ImageLayout::DEPTH_STENCIL_ATTACHMENT || layout == ImageLayout::DEPTH_STENCIL_READ_ONLY ||
                   layout == ImageLayout::PRESENT;
        }

        inline FrameError CompileError(HRESULT result)
        {
            return {FrameErrorCode::COMPILE_FAILED, {}, D3D12Error(result)};
        }

        struct D3D12ResolvedBindings {
            std::vector<D3D12DescriptorTable> tables;
            std::vector<D3D12UniformAddress>  uniforms;
        };
        using D3D12BindingCache = std::map<const FrameBindingGroup *, std::vector<D3D12DescriptorTable>, FrameBindingGroupLess>;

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
                                                                             uint64_t                        &bgMisses);

        std::variant<FrameError, D3D12ComputeStep> ResolveD3D12Compute(D3D12Device                     &device,
                                                                       D3D12FrameContext               &context,
                                                                       BackendFrameSlot                 slot,
                                                                       const FrameGraphData            &data,
                                                                       const FrameResourceBindings     &frameBindings,
                                                                       const ResolvedFrameGraphHandles &resolved,
                                                                       const FrameComputePass          &pass,
                                                                       std::span<D3D12Buffer *const>    buffers,
                                                                       std::span<D3D12Image *const>     images,
                                                                       D3D12FrameEncoder               &encoder,
                                                                       D3D12BindingCache               &cache,
                                                                       std::vector<D3D12_SAMPLER_DESC> &samplerScratch,
                                                                       uint32_t                        &nativeCreated,
                                                                       uint64_t                        &bgHits,
                                                                       uint64_t                        &bgMisses);

        struct ReadOnlyDepthTarget {
            uint32_t logical     = UINT32_MAX;
            uint32_t physical    = UINT32_MAX;
            uint32_t subresource = 0;
        };

        class D3D12CompileState final {
        public:
            D3D12CompileState(D3D12Device                     &device,
                              D3D12FrameContext               &context,
                              BackendFrameSlot                 slot,
                              const ResolvedFrameGraphHandles &resolved,
                              const FrameGraphData            &data,
                              const FrameGraphAnalysis        &analysis)
                : device(device)
                , context(context)
                , slot(slot)
                , resolvedHandles(resolved)
                , data(data)
                , analysis(analysis)
                , scratch(context.GetCompileScratch(slot.slot))
            {
            }

            D3D12CompileResult Compile(std::shared_ptr<const FrozenFrameGraph> graph);

        private:
            // D3D12GraphResources.cpp
            std::optional<FrameError> ValidateCapabilities();
            std::optional<FrameError> PrepareResources();
            void                      ActivateAliasedBuffer(uint32_t physical, std::vector<D3D12_RESOURCE_BARRIER> &out);
            void                      ActivateAliasedImage(uint32_t physical, std::vector<D3D12_RESOURCE_BARRIER> &out);
            static void               Access(uint32_t                             logical,
                                             uint32_t                             physical,
                                             ID3D12Resource                      *resource,
                                             std::vector<D3D12_RESOURCE_STATES>  &states,
                                             std::vector<uint32_t>               &owners,
                                             D3D12_RESOURCE_STATES                target,
                                             std::vector<D3D12_RESOURCE_BARRIER> &out,
                                             uint32_t                             subresource,
                                             std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut = nullptr);
            void                      BufferBarrier(uint32_t                             i,
                                                    D3D12_RESOURCE_STATES                target,
                                                    std::vector<D3D12_RESOURCE_BARRIER> &out,
                                                    std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut = nullptr);
            void                      ImageBarrier(uint32_t                             i,
                                                   D3D12_RESOURCE_STATES                target,
                                                   std::vector<D3D12_RESOURCE_BARRIER> &out,
                                                   const ImageSubRange                 &range,
                                                   std::vector<D3D12_RESOURCE_BARRIER> *aliasingOut = nullptr);
            void                      ImageWriteBarrier(uint32_t             i,
                                                        D3D12_RESOURCE_STATES target,
                                                        D3D12EncodeTask      &task,
                                                        const ImageSubRange  &range,
                                                        bool                  needsInitialization);
            bool                      ValidBufferUsage(uint32_t i, bool source) const;
            std::optional<FrameError> PrepareTransferBuffers(uint32_t index, D3D12EncodeTask &task);
            std::optional<FrameError>
            PrepareInputs(uint32_t index, D3D12EncodeTask &task, std::optional<ReadOnlyDepthTarget> readOnlyDepth = {});
            std::optional<FrameError> CompileRasterBindings(const RasterDraw &draw, D3D12Shader *shader, D3D12GraphDraw &native);

            // D3D12PassLowering.cpp
            std::optional<FrameError> PrepareRasterScope(const FrameRasterPass              &pass,
                                                         const ResolvedRasterColors         &colors,
                                                         Extent2D                            extent,
                                                         D3D12EncodeTask                    &task,
                                                         D3D12RasterScope                   &scope,
                                                         std::optional<ReadOnlyDepthTarget> &outReadOnlyDepth);
            std::optional<FrameError> CompileRasterDraws(uint32_t                           index,
                                                         const FrameRasterPass             &pass,
                                                         const ResolvedRasterColors        &colors,
                                                         SampleCount                        sampleCount,
                                                         std::optional<ReadOnlyDepthTarget> readOnlyDepth,
                                                         D3D12EncodeTask                   &task,
                                                         D3D12RasterScope                  &scope);
            std::optional<FrameError> CompilePass(uint32_t index, const BufferCopyPass &copy);
            std::optional<FrameError> CompilePass(uint32_t index, const BufferImageCopyPass &copy);
            std::optional<FrameError> CompilePass(uint32_t index, const FrameComputePass &compute);
            std::optional<FrameError> CompilePass(uint32_t index, const ClearImagePass &clear);
            std::optional<FrameError> CompilePass(uint32_t index, const FrameRasterPass &pass);
            D3D12CompileResult        Finish(std::shared_ptr<const FrozenFrameGraph> graph);

            D3D12Device                        &device;
            D3D12FrameContext                  &context;
            BackendFrameSlot                    slot;
            const ResolvedFrameGraphHandles    &resolvedHandles;
            const FrameGraphData               &data;
            const FrameGraphAnalysis           &analysis;
            D3D12CompileScratch                &scratch;
            std::unique_ptr<D3D12CompiledFrame> plan         = std::make_unique<D3D12CompiledFrame>();
            D3D12FrameEncoder                  *encoder      = nullptr;
            bool                                depthResolve = false;
            bool                                scratchUsed  = false;
            D3D12_CPU_DESCRIPTOR_HANDLE         nextTarget{};
            D3D12_CPU_DESCRIPTOR_HANDLE         nextDepth{};
            D3D12BindingCache                   bindingGroups;
        };
    } // namespace d3d12_rdg
} // namespace sky::aurora
