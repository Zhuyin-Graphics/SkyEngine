#pragma once

#include <MetalBuffer.h>
#include <MetalEncoder.h>
#include <MetalImage.h>
#include <MetalSampler.h>
#include <aurora/rhi/PipelineState.h>
#include <common/FrameContext.h>
#include <common/FrameTransientPool.h>

#include <array>
#include <cstdint>
#include <vector>

namespace sky::aurora {
    class MetalDevice;
    class MetalCommandBuffer;

    struct MetalCopyBufferStep {
        MetalBuffer *source            = nullptr;
        MetalBuffer *destination       = nullptr;
        uint64_t     size              = 0;
        uint64_t     sourceOffset      = 0;
        uint64_t     destinationOffset = 0;
    };
    struct MetalCopyImageStep {
        MetalBuffer    *buffer = nullptr;
        MetalImage     *image  = nullptr;
        BufferImageCopy region;
        bool            upload = true;
    };
    struct MetalSampledDepthCopyStep {
        MetalImage *source      = nullptr;
        MetalImage *destination = nullptr;
        uint32_t    baseMip = 0, mipCount = 1, baseLayer = 0, layerCount = 1;
        Extent2D    extent;
    };

    // Pre-resolved native MSL argument bindings (zero MetalResourceGroup/DescriptorEncoder overhead).
    struct MetalDirectBufferBinding {
        uint8_t      stage              = 0; // 0 = VS, 1 = FS, 2 = CS
        uint32_t     slot               = 0;
        MetalBuffer *buffer             = nullptr;
        uint64_t     offset             = 0;
        uint32_t     dynamicOffsetIndex = UINT32_MAX;
    };
    struct MetalDirectTextureBinding {
        uint8_t     stage = 0;
        uint32_t    slot  = 0;
        MetalImage *image = nullptr;
    };
    struct MetalDirectSamplerBinding {
        uint8_t       stage   = 0;
        uint32_t      slot    = 0;
        MetalSampler *sampler = nullptr;
    };
    struct MetalDirectBindingTable {
        std::vector<MetalDirectBufferBinding>  buffers;
        std::vector<MetalDirectTextureBinding> textures;
        std::vector<MetalDirectSamplerBinding> samplers;
    };
    struct MetalDirectBindingSet {
        std::shared_ptr<const MetalDirectBindingTable> table;
        std::vector<uint32_t>                          dynamicOffsets;
    };

    struct MetalDraw {
        CounterPtr<GraphicsPipeline>       pipeline;
        std::vector<MetalDirectBindingSet> sets;
        FramePushConstants                 pushConstants;
        std::array<uint32_t, 2>            pushConstantSlots = {UINT32_MAX, UINT32_MAX};
        uint32_t                           pushConstantSize  = 0;
        std::vector<BufferView>            vertexBuffers;
        MetalBuffer                       *indexBuffer = nullptr;
        uint64_t                           indexOffset = 0;
        IndexType                          indexType   = IndexType::U32;
        CmdDrawLinear                      command;
        CmdDrawIndexed                     indexed;
        Rect2D                             scissor;
        bool                               isIndexed         = false;
        MetalBuffer                       *indirectBuffer    = nullptr;
        uint64_t                           indirectOffset    = 0;
        uint32_t                           indirectDrawCount = 0;
        uint32_t                           indirectStride    = 0;
    };
    struct MetalColorAttachment {
        MetalImage *image = nullptr;
        LoadOp      load  = LoadOp::CLEAR;
        StoreOp     store = StoreOp::STORE;
        ClearValue  clear{};
    };
    struct MetalRasterStep {
        std::array<MetalColorAttachment, MAX_COLOR_ATTACHMENTS> colors{};
        uint32_t                                                colorCount    = 0;
        MetalImage                                             *depth         = nullptr;
        LoadOp                                                  depthLoad     = LoadOp::DONT_CARE;
        StoreOp                                                 depthStore    = StoreOp::DONT_CARE;
        bool                                                    depthReadOnly = false;
        ClearValue                                              depthClear{};
        Extent2D                                                extent{};
        MetalRenderingResolves                                  resolves;
        std::vector<MetalDraw>                                  draws;
    };
    struct MetalComputeStep {
        CounterPtr<ComputePipeline>        pipeline;
        std::vector<MetalDirectBindingSet> sets;
        FramePushConstants                 pushConstants;
        uint32_t                           pushConstantSlot = UINT32_MAX;
        uint32_t                           pushConstantSize = 0;
        uint32_t                           groupsX = 1, groupsY = 1, groupsZ = 1;
        MetalBuffer                       *indirectBuffer = nullptr;
        uint64_t                           indirectOffset = 0;
    };
    struct MetalCustomStep {
        std::shared_ptr<const FrameCustomPassEncoder> encoder;
        std::vector<Image *>                          images;
        std::vector<Buffer *>                         buffers;
    };
    struct MetalStepSync {
        std::vector<uint32_t> waitFences;
        uint32_t              signalFence = UINT32_MAX;
    };
    using MetalStep =
        std::variant<MetalCopyBufferStep, MetalCopyImageStep, MetalSampledDepthCopyStep, MetalRasterStep, MetalComputeStep, MetalCustomStep>;

    class MetalFrameEncoder final {
    public:
        std::optional<FrameError> Encode(MetalDevice &, MetalCommandBuffer &) const;

        std::vector<MetalStep>                steps;
        std::vector<MetalStepSync>            stepSyncs;
        uint32_t                              aliasFenceCount = 0;
        std::vector<CounterPtr<MetalImage>>   views;
        std::vector<CounterPtr<MetalSampler>> pinnedSamplers;
    };

    class MetalCompiledFrame final : public BackendCompiledFrame {
    public:
        CompiledFrameIdentity GetIdentity() const noexcept override
        {
            return reservation.identity;
        }

        FrameResourceBindings                   resources;
        FramePlanLease                          reservation;
        std::shared_ptr<const FrozenFrameGraph> graph;
        std::vector<uint32_t>                   livePasses;
        std::vector<ImageContentSnapshot>       finalImageContents;
        std::unique_ptr<MetalFrameEncoder>      encoder;
        uint32_t                                mergedRenderPasses   = 0;
        uint32_t                                mergedSubpasses      = 0;
        uint32_t                                memorylessImages     = 0;
        uint64_t                                memorylessSavedBytes = 0;
        uint32_t                                elidedStoreOps       = 0;
    };
    using MetalCompileResult = std::variant<FrameError, FrameNoWork, std::unique_ptr<MetalCompiledFrame>>;

    class MetalFrameCompiler final {
    public:
        explicit MetalFrameCompiler(MetalDevice &device) : device(device)
        {
        }
        MetalCompileResult Compile(std::shared_ptr<const FrozenFrameGraph> graph, uint64_t epoch, const ResolvedFrameGraphHandles &resolved);

    private:
        MetalDevice &device;
    };
} // namespace sky::aurora
