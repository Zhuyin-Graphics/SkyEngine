#include "MetalFrameCompiler.h"

#include "MetalBindlessTable.h"
#include "MetalMSLSlots.h"
#include "MetalUtils.h"
#import <Metal/Metal.h>
#include <MetalCommandPool.h>
#include <MetalDevice.h>
#include <MetalPipelineState.h>
#include <MetalSampler.h>
#include <MetalShader.h>
#include <aurora/rdg/FrameBindingLookup.h>
#include <aurora/rdg/FrameBindings.h>
#include <aurora/rhi/Shader.h>
#include <common/RenderPassPlanner.h>
#include <core/platform/Platform.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <span>
#include <tuple>
#include <utility>

namespace sky::aurora {
    static_assert(sizeof(CmdDrawLinear) == sizeof(MTLDrawPrimitivesIndirectArguments));
    static_assert(sizeof(CmdDrawIndexed) == sizeof(MTLDrawIndexedPrimitivesIndirectArguments));
    static_assert(sizeof(CmdDispatch) == sizeof(MTLDispatchThreadgroupsIndirectArguments));
    namespace {
        struct DynamicBufferMeta {
            uint32_t binding   = 0;
            uint64_t baseOff   = 0;
            uint64_t range     = 0;
            uint64_t bufSize   = 0;
            uint32_t alignment = 1;
        };

        struct CachedMetalDirectGroup {
            std::shared_ptr<MetalDirectBindingTable> table;
            std::vector<DynamicBufferMeta>           dynamicMeta;
            std::vector<MetalSampledDepthCopyStep>   refreshCopies;
        };
        using MetalBindingCache = std::map<const FrameBindingGroup *, CachedMetalDirectGroup, FrameBindingGroupLess>;

        FrameError MakeError(FrameErrorCode code, const char *message = nullptr)
        {
            return FrameError{code, message ? message : std::string{}};
        }

        struct RenderEncoderGuard {
            MetalCommandBuffer         *cmd = nullptr;
            id<MTLRenderCommandEncoder> enc = nil;

            RenderEncoderGuard(MetalCommandBuffer *command, id<MTLRenderCommandEncoder> encoder) noexcept : cmd(command), enc(encoder)
            {
            }
            RenderEncoderGuard(const RenderEncoderGuard &)            = delete;
            RenderEncoderGuard &operator=(const RenderEncoderGuard &) = delete;
            ~RenderEncoderGuard()
            {
                if (enc != nil) {
                    cmd->NotifyEncoderWillEnd();
                    [enc endEncoding];
                    enc = nil;
                    cmd->NotifyEncoderEnd();
                }
            }
        };

        struct ComputeEncoderGuard {
            MetalCommandBuffer          *cmd = nullptr;
            id<MTLComputeCommandEncoder> enc = nil;

            ComputeEncoderGuard(MetalCommandBuffer *command, id<MTLComputeCommandEncoder> encoder) noexcept : cmd(command), enc(encoder)
            {
            }
            ComputeEncoderGuard(const ComputeEncoderGuard &)            = delete;
            ComputeEncoderGuard &operator=(const ComputeEncoderGuard &) = delete;
            ~ComputeEncoderGuard()
            {
                if (enc != nil) {
                    cmd->NotifyEncoderWillEnd();
                    [enc endEncoding];
                    enc = nil;
                    cmd->NotifyEncoderEnd();
                }
            }
        };

        struct BlitEncoderGuard {
            MetalCommandBuffer       *cmd = nullptr;
            id<MTLBlitCommandEncoder> enc = nil;

            BlitEncoderGuard(MetalCommandBuffer *command, id<MTLBlitCommandEncoder> encoder) noexcept : cmd(command), enc(encoder)
            {
            }
            BlitEncoderGuard(const BlitEncoderGuard &)            = delete;
            BlitEncoderGuard &operator=(const BlitEncoderGuard &) = delete;
            ~BlitEncoderGuard()
            {
                if (enc != nil) {
                    cmd->NotifyEncoderWillEnd();
                    [enc endEncoding];
                    enc = nil;
                    cmd->NotifyEncoderEnd();
                }
            }
        };

        ShaderTextureType InspectMetalTextureType(id<MTLTexture> texture, PixelFormat format) noexcept
        {
            ShaderTextureType    actual{};
            const MTLTextureType type = texture.textureType;
            switch (type) {
            case MTLTextureType1D: actual.dimension = ShaderTextureDimension::D1; break;
            case MTLTextureType1DArray:
                actual.dimension = ShaderTextureDimension::D1;
                actual.arrayed   = true;
                break;
            case MTLTextureType2D: actual.dimension = ShaderTextureDimension::D2; break;
            case MTLTextureType2DArray:
                actual.dimension = ShaderTextureDimension::D2;
                actual.arrayed   = true;
                break;
            case MTLTextureType2DMultisample:
                actual.dimension    = ShaderTextureDimension::D2;
                actual.multisampled = true;
                break;
            case MTLTextureTypeCube: actual.dimension = ShaderTextureDimension::CUBE; break;
            case MTLTextureTypeCubeArray:
                actual.dimension = ShaderTextureDimension::CUBE;
                actual.arrayed   = true;
                break;
            case MTLTextureType3D: actual.dimension = ShaderTextureDimension::D3; break;
            default:
                if (@available(macOS 10.14, iOS 14.0, *)) {
                    if (type == MTLTextureType2DMultisampleArray) {
                        actual.dimension    = ShaderTextureDimension::D2;
                        actual.arrayed      = true;
                        actual.multisampled = true;
                    }
                }
                break;
            }
            actual.scalarType = InferPixelFormatScalarType(format);
            return actual;
        }

        std::optional<FrameError> ValidateDirectBuffer(MetalDevice            &device,
                                                       const MetalShader      &shader,
                                                       uint32_t                set,
                                                       const ShaderResource   &resource,
                                                       MetalBuffer            *buffer,
                                                       uint64_t                offset,
                                                       uint64_t                range,
                                                       uint64_t               &resolvedRange,
                                                       uint32_t               &outAlignment)
        {
            const bool uniform =
                resource.type == ShaderResourceType::UNIFORM_BUFFER || resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
            const bool storage =
                resource.type == ShaderResourceType::STORAGE_BUFFER || resource.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
            const bool dynamic =
                resource.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC || resource.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
            if ((!uniform && !storage) || !buffer || buffer->GetDevice() != &device || offset >= buffer->GetSize() || (dynamic && !range) ||
                (range && range > buffer->GetSize() - offset))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal buffer binding type, owner, or range");
            if (!buffer->GetNativeHandle() ||
                !buffer->GetDescriptor().usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal buffer binding has invalid native storage or usage");
            resolvedRange = range ? range : buffer->GetSize() - offset;
            if (uniform) {
                outAlignment = std::max(1u, device.GetCapability().minUniformBufferOffsetAlignment);
                if (offset % outAlignment)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal uniform buffer offset is misaligned");
                for (const auto &block : shader.GetReflection().blocks) {
                    if (block.set == set && block.binding == resource.binding && resolvedRange < block.size)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal uniform buffer range is smaller than target block");
                }
            } else {
                outAlignment = resource.bufferKind == ShaderBufferKind::RAW ? 4u : resource.elementStride;
                if (!outAlignment || offset % outAlignment || resolvedRange % outAlignment)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal storage buffer range does not match reflected stride");
            }
            return {};
        }

        std::optional<FrameError> ValidateDirectTexture(MetalDevice          &device,
                                                        const ShaderResource &resource,
                                                        MetalImage           *image,
                                                        bool                  storage)
        {
            if (!image || image->GetDevice() != &device)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal image binding or owner");
            const auto &desc  = image->GetDescriptor();
            const auto  usage = storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED;
            if (!desc.usage.TestBit(usage))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal image binding usage");
            id<MTLTexture> texture = (__bridge id<MTLTexture>)image->GetNativeHandle();
            if (!texture)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image binding has no native texture");
            if (!MatchesShaderTextureShape(InspectMetalTextureType(texture, image->GetPixelFormat()), resource.texture))
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal texture shape or scalar type differs from target reflection");
            return {};
        }

        std::optional<FrameError> ValidateComputeInputs(MetalDevice                     &device,
                                                        const FrameComputePass          &pass,
                                                        const FrameResourceBindings     &bindings,
                                                        const ResolvedFrameGraphHandles &resolved)
        {
            const auto passBindings = ResolveComputeBindings(pass);
            auto      *rawShader    = resolved.FindShader(pass.shader);
            if (!rawShader || rawShader->GetDevice() != &device)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal compute shader owner mismatch");
            const auto *shader = static_cast<const MetalShader *>(rawShader);
            if (!shader->GetComputeFunction() || shader->GetComputeFunction()->GetStage() != ShaderStageFlagBit::CS || shader->GetVertexFunction() ||
                shader->GetFragmentFunction())
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compute pass requires a compute-only shader");
            const auto                              &reflection = shader->GetReflection();
            const FrameBindingLookup<ShaderResource> resourceBindings(reflection.resources);
            const auto                               nativeDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
            if (!nativeDevice)
                return MakeError(FrameErrorCode::UNSUPPORTED, "Metal compute device is unavailable");
            const auto       maximum  = nativeDevice.maxThreadsPerThreadgroup;
            const NSUInteger limits[] = {maximum.width, maximum.height, maximum.depth};
            for (uint32_t axis = 0; axis < 3; ++axis) {
                const auto threads = reflection.threadGroupSize[axis];
                if (!threads)
                    return MakeError(FrameErrorCode::UNSUPPORTED, "Metal requires reflected compute threadgroup dimensions");
                if (threads > limits[axis])
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compute threadgroup exceeds Metal device limits");
            }
            for (const auto &binding : passBindings.buffers) {
                const auto *resource = resourceBindings.Find(binding.set, binding.binding);
                if (!resource)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing compute buffer reflection");
                const auto *buffer = static_cast<const MetalBuffer *>(bindings.buffers[binding.range.buffer.index].Get());
                const auto  range  = ResolveFrameBufferRange(binding, buffer->GetSize());
                if (const auto *error = std::get_if<FrameError>(&range))
                    return *error;
                const auto &desc = buffer->GetDescriptor();
                const bool  uniform =
                    resource->type == ShaderResourceType::UNIFORM_BUFFER || resource->type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                const bool supportedMemory = desc.memory == MemoryType::GPU_ONLY || desc.memory == MemoryType::CPU_ONLY ||
                                             desc.memory == MemoryType::CPU_TO_GPU || desc.memory == MemoryType::GPU_TO_CPU;
                if (!desc.usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE) || !supportedMemory)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal compute buffer usage/memory");
                if (uniform) {
                    const auto alignment = device.GetCapability().minUniformBufferOffsetAlignment;
                    if (!alignment || binding.range.offset % alignment || binding.dynamicOffset % alignment)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal compute uniform offset alignment");
                }
                const auto native = (__bridge id<MTLBuffer>)buffer->GetNativeHandle();
                if (!native)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal compute buffer is missing native storage");
            }
            return {};
        }

        MetalImage *MakeView(MetalImage                          *base,
                             uint32_t                             baseMip,
                             uint32_t                             mipCount,
                             uint32_t                             baseLayer,
                             uint32_t                             layerCount,
                             std::vector<CounterPtr<MetalImage>> &views,
                             ImageViewType                        type = ImageViewType::VIEW_2D)
        {
            if (!base)
                return nullptr;
            auto *view = base->CreateView(baseMip, mipCount, baseLayer, layerCount, type == ImageViewType::VIEW_2D_ARRAY);
            if (!view)
                return nullptr;
            views.emplace_back(view);
            return view;
        }

        using SampledDepthCopies = std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, MetalSampledDepthCopyStep>;

        std::variant<FrameError, const CachedMetalDirectGroup *>
        MaterializeRasterDirectGroup(MetalDevice                           &device,
                                     const FrameGraphData                  &data,
                                     const FrameResourceBindings           &bindings,
                                     const ResolvedFrameGraphHandles       &resolved,
                                     const FrameBindingGroup               &logical,
                                     std::vector<CounterPtr<MetalImage>>   &views,
                                     std::vector<CounterPtr<MetalSampler>> &pinnedSamplers,
                                     MetalBindingCache                     &groupCache,
                                     SampledDepthCopies                    &sampledDepthCopies,
                                     uint64_t                              &cacheHits,
                                     uint64_t                              &cacheMisses)
        {
            if (const auto cached = groupCache.find(&logical); cached != groupCache.end()) {
                ++cacheHits;
                return &cached->second;
            }
            ++cacheMisses;
            const auto &groupData = logical.GetData();
            auto       *rawShader = resolved.FindShader(groupData.layoutOwner);
            if (!rawShader || rawShader->GetDevice() != &device)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal raster group shader owner mismatch");
            const auto *shader  = static_cast<const MetalShader *>(rawShader);
            const auto *setPlan = shader->GetResourceSetPlan(groupData.set);
            if (!setPlan)
                return MakeError(FrameErrorCode::COMPILE_FAILED, "Metal raster group has no linked resource set");

            CachedMetalDirectGroup materialized;
            materialized.table = std::make_shared<MetalDirectBindingTable>();

            std::map<uint32_t, const FrameGroupBufferBinding *> bufMap;
            for (const auto &b : groupData.buffers)
                bufMap.emplace(b.binding, &b);
            std::map<uint32_t, const FrameGroupImageBinding *> imgMap;
            for (const auto &img : groupData.images)
                imgMap.emplace(img.binding, &img);
            std::map<uint32_t, const FrameGroupSamplerBinding *> smpMap;
            for (const auto &smp : groupData.samplers)
                smpMap.emplace(smp.binding, &smp);

            std::vector<const ShaderResource *> setResources;
            for (const auto &res : shader->GetReflection().resources) {
                if (res.set == groupData.set)
                    setResources.push_back(&res);
            }
            std::sort(setResources.begin(), setResources.end(),
                      [](const ShaderResource *a, const ShaderResource *b) { return a->binding < b->binding; });

            for (const ShaderResource *resPtr : setResources) {
                const auto &res = *resPtr;
                if (res.descriptorArray || res.count != 1)
                    return MakeError(FrameErrorCode::UNSUPPORTED, "Unsupported Metal DirectArguments descriptor array");
                if (res.type == ShaderResourceType::INPUT_ATTACHMENT)
                    continue; // Apple GPU programmable blending reads [[color(N)]] directly from tile memory.

                if (IsMetalBufferResource(res.type)) {
                    const auto found = bufMap.find(res.binding);
                    if (found == bufMap.end())
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal raster buffer binding");
                    const auto &b             = *found->second;
                    auto       *buf           = static_cast<MetalBuffer *>(bindings.buffers[b.range.buffer.index].Get());
                    uint64_t    resolvedRange = 0;
                    uint32_t    alignment     = 1;
                    if (auto error = ValidateDirectBuffer(device, *shader, groupData.set, res, buf, b.range.offset, b.range.size, resolvedRange,
                                                          alignment))
                        return *error;
                    const bool dynamic =
                        res.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC || res.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                    uint32_t dynIdx = UINT32_MAX;
                    if (dynamic) {
                        dynIdx = static_cast<uint32_t>(materialized.dynamicMeta.size());
                        materialized.dynamicMeta.push_back({res.binding, b.range.offset, resolvedRange, buf->GetSize(), alignment});
                    }
                    for (uint8_t st = 0; st < 2; ++st) {
                        if (const auto slot = setPlan->stages[st].buffer.find(res.binding); slot != setPlan->stages[st].buffer.end())
                            materialized.table->buffers.push_back({st, slot->second, buf, b.range.offset, dynIdx});
                    }
                } else if (IsMetalTextureResource(res.type)) {
                    const auto found = imgMap.find(res.binding);
                    if (found == imgMap.end())
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal raster image binding");
                    const auto &image    = *found->second;
                    auto       *base     = static_cast<MetalImage *>(bindings.images[image.image.index].Get());
                    const auto &desc     = data.images[image.image.index].descriptor;
                    const auto  mipCount = image.view.mipCount ? image.view.mipCount : desc.mipLevels - image.view.baseMip;
                    const bool  restricted =
                        image.view.baseMip || mipCount != desc.mipLevels || image.view.baseLayer || image.view.layerCount != desc.arrayLayers;
                    MetalImage *sampled = nullptr;
                    if (GetImageFormatInfo(desc.format).hasDepth && image.view.type == ImageViewType::VIEW_2D_ARRAY && restricted) {
                        const auto key =
                            std::make_tuple(image.image.index, image.view.baseMip, mipCount, image.view.baseLayer, image.view.layerCount);
                        if (auto foundCopy = sampledDepthCopies.find(key); foundCopy != sampledDepthCopies.end()) {
                            sampled = foundCopy->second.destination;
                            materialized.refreshCopies.push_back(foundCopy->second);
                        } else {
                            auto copyDesc          = desc;
                            copyDesc.extent.width  = std::max(1u, desc.extent.width >> image.view.baseMip);
                            copyDesc.extent.height = std::max(1u, desc.extent.height >> image.view.baseMip);
                            copyDesc.mipLevels     = mipCount;
                            copyDesc.arrayLayers   = image.view.layerCount;
                            copyDesc.usage         = ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_DST;
                            copyDesc.viewUsage     = {};
                            copyDesc.memory        = MemoryType::GPU_ONLY;
                            auto copy              = std::make_unique<MetalImage>(device);
                            if (desc.samples != SampleCount::X1)
                                return MakeError(FrameErrorCode::UNSUPPORTED, "Metal sampled depth copies require one sample");
                            if (!copy->Init(copyDesc, true))
                                return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal sampled depth copy allocation failed");
                            sampled = copy.release();
                            views.emplace_back(sampled);
                            // Restricted depth-array mip views can sample the wrong parent mip on Intel Metal.
                            const MetalSampledDepthCopyStep refresh{base,
                                                                    sampled,
                                                                    image.view.baseMip,
                                                                    mipCount,
                                                                    image.view.baseLayer,
                                                                    image.view.layerCount,
                                                                    {copyDesc.extent.width, copyDesc.extent.height}};
                            sampledDepthCopies.emplace(key, refresh);
                            materialized.refreshCopies.push_back(refresh);
                        }
                    } else {
                        sampled = (restricted || image.view.layerCount != desc.arrayLayers ||
                                   (image.view.type == ImageViewType::VIEW_2D_ARRAY && desc.arrayLayers == 1))
                                      ? MakeView(base, image.view.baseMip, mipCount, image.view.baseLayer, image.view.layerCount, views,
                                                 image.view.type)
                                      : base;
                    }
                    if (!sampled)
                        return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal sampled image view creation failed");
                    if (auto error = ValidateDirectTexture(device, res, sampled, res.type == ShaderResourceType::STORAGE_IMAGE))
                        return *error;
                    for (uint8_t st = 0; st < 2; ++st) {
                        if (const auto slot = setPlan->stages[st].texture.find(res.binding); slot != setPlan->stages[st].texture.end())
                            materialized.table->textures.push_back({st, slot->second, sampled});
                    }
                } else if (res.type == ShaderResourceType::SAMPLER) {
                    const auto found      = smpMap.find(res.binding);
                    auto      *rawSampler = found != smpMap.end() ? resolved.FindSampler(found->second->sampler) : nullptr;
                    if (found == smpMap.end() || res.sampler != ShaderSamplerType::REGULAR || !rawSampler || rawSampler->GetDevice() != &device)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal raster sampler binding");
                    auto *smp = static_cast<MetalSampler *>(rawSampler);
                    if (!smp->GetNativeHandle())
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal sampler has no native state");
                    pinnedSamplers.emplace_back(smp);
                    for (uint8_t st = 0; st < 2; ++st) {
                        if (const auto slot = setPlan->stages[st].sampler.find(res.binding); slot != setPlan->stages[st].sampler.end())
                            materialized.table->samplers.push_back({st, slot->second, smp});
                    }
                }
            }

            const auto cached = groupCache.emplace(&logical, std::move(materialized));
            return &cached.first->second;
        }

        std::optional<FrameError> ValidateDynamicOffsets(const CachedMetalDirectGroup &group, const std::vector<uint32_t> &offsets)
        {
            if (offsets.size() != group.dynamicMeta.size())
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal dynamic offset count mismatch");
            for (size_t i = 0; i < offsets.size(); ++i) {
                const auto &meta = group.dynamicMeta[i];
                const auto  off  = offsets[i];
                if (!meta.alignment || (off % meta.alignment) != 0 || meta.baseOff > meta.bufSize || off > meta.bufSize - meta.baseOff ||
                    meta.range > meta.bufSize - meta.baseOff - off)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal dynamic offset exceeds alignment or buffer bounds");
            }
            return {};
        }

        std::optional<FrameError> ResolveDraws(MetalDevice                                       &device,
                                               const FrameGraphData                              &data,
                                               const FrameResourceBindings                       &bindings,
                                               const ResolvedFrameGraphHandles                   &resolved,
                                               const FrameRasterPass                             &raster,
                                               const AttachmentFormat                            &unionFormat,
                                               uint32_t                                           activeColorMask,
                                               const std::array<uint32_t, MAX_COLOR_ATTACHMENTS> &colorSourceIndices,
                                               bool                                               subpassUsesDepth,
                                               bool                                               subpassDepthReadOnly,
                                               std::vector<CounterPtr<MetalImage>>               &views,
                                               std::vector<CounterPtr<MetalSampler>>             &pinnedSamplers,
                                               std::vector<MetalStep>                            &steps,
                                               std::vector<MetalDraw>                            &out,
                                               FramePipelineCache                                &pipelines,
                                               MetalBindingCache                                 &groupCache,
                                               SampledDepthCopies                                &sampledDepthCopies,
                                               std::set<const MetalImage *>                      &refreshedCopies,
                                               uint64_t                                          &cacheHits,
                                               uint64_t                                          &cacheMisses)
        {
            const uint32_t fullMask = unionFormat.numColors ? ((1u << unionFormat.numColors) - 1u) : 0u;
            uint64_t       scopeKey = 0;
            if (activeColorMask != fullMask || !subpassUsesDepth || subpassDepthReadOnly) {
                scopeKey = (uint64_t{activeColorMask} << 2) | (uint64_t{subpassUsesDepth ? 1u : 0u} << 1) | uint64_t{subpassDepthReadOnly ? 1u : 0u};
                if (!scopeKey)
                    scopeKey = 1ull;
            }
            for (const auto &source : raster.draws) {
                const auto sourceBindings = ResolveRasterBindings(source);
                auto      *rawShader      = resolved.FindShader(source.shader);
                if (!rawShader || rawShader->GetDevice() != &device)
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal raster shader owner mismatch");
                const auto *mtlShader = static_cast<const MetalShader *>(rawShader);
                for (const auto &sampler : sourceBindings.samplers) {
                    auto *rawSampler = resolved.FindSampler(sampler.sampler);
                    if (!rawSampler || rawSampler->GetDevice() != &device)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal raster sampler owner mismatch");
                }
                const auto alignment = device.GetCapability().minUniformBufferOffsetAlignment;
                for (const auto &uniform : sourceBindings.uniforms)
                    if (!alignment || uniform.range.offset % alignment || uniform.dynamicOffset % alignment)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal raster uniform offset alignment");
                MetalDraw draw;
                draw.command              = source.command;
                draw.indexed              = source.indexed ? source.indexed->command : CmdDrawIndexed{};
                draw.isIndexed            = source.indexed.has_value();
                draw.scissor              = source.scissor;
                draw.pushConstants        = source.pushConstants;
                draw.pushConstantSlots[0] = mtlShader->GetPushConstantSlot(0);
                draw.pushConstantSlots[1] = mtlShader->GetPushConstantSlot(1);
                draw.pushConstantSize     = mtlShader->GetPushConstantSize();
                if (source.indirect) {
                    if (source.indirect->drawCount > 1 && !device.GetFeature().multiDrawIndirect)
                        return MakeError(FrameErrorCode::UNSUPPORTED, "Metal device does not support multi-draw indirect");
                    if (!device.GetFeature().firstInstanceIndirect)
                        return MakeError(FrameErrorCode::UNSUPPORTED, "Metal device does not support indirect first instance");
                    const auto layout = ResolveIndirectArgumentLayout(source.indexed ? IndirectCommandKind::DRAW_INDEXED : IndirectCommandKind::DRAW,
                                                                      source.indirect->drawCount, source.indirect->stride);
                    if (const auto *error = std::get_if<FrameError>(&layout))
                        return *error;
                    draw.indirectBuffer    = static_cast<MetalBuffer *>(bindings.buffers[source.indirect->arguments.buffer.index].Get());
                    draw.indirectOffset    = source.indirect->arguments.offset;
                    draw.indirectDrawCount = source.indirect->drawCount;
                    draw.indirectStride    = std::get<IndirectArgumentLayout>(layout).stride;
                }

                PipelineState state = RasterPipelineState(source, unionFormat.numColors);
                for (uint32_t u = 0; u < unionFormat.numColors; ++u) {
                    if (activeColorMask & (1u << u)) {
                        const uint32_t srcIdx = colorSourceIndices[u];
                        state.blendStates[u]  = ResolveDrawBlendState(source, srcIdx != UINT32_MAX ? srcIdx : u);
                    } else {
                        state.blendStates[u]           = BlendState{};
                        state.blendStates[u].blendEn   = false;
                        state.blendStates[u].writeMask = 0;
                    }
                }
                if (!subpassUsesDepth) {
                    state.depthStencil.depthTest  = false;
                    state.depthStencil.depthWrite = false;
                } else if (subpassDepthReadOnly) {
                    state.depthStencil.depthWrite = false;
                }
                GraphicsPipeline::Descriptor pipelineDesc{&state, rawShader, unionFormat};
                auto                         pipeline = pipelines.Acquire(
                    FramePipelineKey{source, unionFormat, scopeKey, 0u, state.blendStates, rawShader->GetUniqueId()},
                    [&]() -> std::variant<FrameError, CounterPtr<GraphicsPipeline>> {
                        CounterPtr<GraphicsPipeline> created(device.CreatePipelineState(pipelineDesc));
                        if (!created)
                            return MakeError(FrameErrorCode::COMPILE_FAILED, "Metal raster pipeline creation failed");
                        return created;
                    });
                if (const auto *error = std::get_if<FrameError>(&pipeline))
                    return *error;
                draw.pipeline = std::move(std::get<CounterPtr<GraphicsPipeline>>(pipeline));

                auto groupFor = [&](uint32_t set) -> std::optional<FrameError> {
                    auto compiled = MaterializeRasterDirectGroup(device, data, bindings, resolved, *source.groups[set].group, views, pinnedSamplers,
                                                                 groupCache, sampledDepthCopies, cacheHits, cacheMisses);
                    if (const auto *error = std::get_if<FrameError>(&compiled))
                        return *error;
                    const auto &materialized = *std::get<const CachedMetalDirectGroup *>(compiled);
                    for (const auto &refresh : materialized.refreshCopies)
                        if (refreshedCopies.insert(refresh.destination).second)
                            steps.emplace_back(refresh);
                    std::vector<std::pair<uint32_t, uint32_t>> offsets;
                    for (const auto &resource : mtlShader->GetReflection().resources) {
                        if (resource.set != set)
                            continue;
                        if (resource.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC)
                            return MakeError(FrameErrorCode::UNSUPPORTED, "Metal raster dynamic storage buffers are not supported");
                        if (resource.type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC)
                            continue;
                        const auto binding = std::find_if(sourceBindings.uniforms.begin(), sourceBindings.uniforms.end(),
                                                          [&](const auto &value) { return value.set == set && value.binding == resource.binding; });
                        if (binding == sourceBindings.uniforms.end())
                            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal raster dynamic uniform binding");
                        offsets.emplace_back(resource.binding, binding->dynamicOffset);
                    }
                    std::sort(offsets.begin(), offsets.end());
                    MetalDirectBindingSet nativeSet{materialized.table, {}};
                    nativeSet.dynamicOffsets.reserve(offsets.size());
                    for (const auto &[binding, offset] : offsets)
                        nativeSet.dynamicOffsets.push_back(offset);
                    if (auto error = ValidateDynamicOffsets(materialized, nativeSet.dynamicOffsets))
                        return error;
                    draw.sets.push_back(std::move(nativeSet));
                    return {};
                };
                for (const auto &image : sourceBindings.images)
                    if (image.view.type != ImageViewType::VIEW_2D && image.view.type != ImageViewType::VIEW_2D_ARRAY)
                        return MakeError(FrameErrorCode::UNSUPPORTED, "Unsupported Metal raster image view type");
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    if (!source.groups[set].group)
                        continue;
                    if (auto error = groupFor(set))
                        return error;
                }

                for (const auto &stream : source.vertices) {
                    auto *buffer = static_cast<MetalBuffer *>(bindings.buffers[stream.range.buffer.index].Get());
                    draw.vertexBuffers.push_back({buffer, stream.range.offset, stream.range.size});
                }
                if (source.indexed) {
                    draw.indexBuffer = static_cast<MetalBuffer *>(bindings.buffers[source.indexed->range.buffer.index].Get());
                    draw.indexOffset = source.indexed->range.offset;
                    draw.indexType   = source.indexed->type;
                }
                out.push_back(std::move(draw));
            }
            return {};
        }

        class MetalPassCompiler final {
        public:
            MetalPassCompiler(MetalDevice                     *device,
                              const FrameGraphData            &data,
                              const FrameResourceBindings     &bindings,
                              const ResolvedFrameGraphHandles &resolved,
                              MetalFrameEncoder               &plan,
                              bool                             allowDepthStencilResolve,
                              uint8_t                          depthResolveModeMask,
                              std::vector<uint8_t>            *writtenAsColorScratch)
                : device(device)
                , data(data)
                , bindings(bindings)
                , resolved(resolved)
                , plan(plan)
                , allowDepthStencilResolve(allowDepthStencilResolve)
                , depthResolveModeMask(depthResolveModeMask)
                , writtenAsColorScratch(writtenAsColorScratch)
            {
            }
            uint64_t GetBindingGroupCacheHits() const noexcept
            {
                return bindingGroupCacheHits;
            }
            uint64_t GetBindingGroupCacheMisses() const noexcept
            {
                return bindingGroupCacheMisses;
            }
            std::optional<FrameError> Compile(const BufferCopyPass &copy)
            {
                auto *source      = static_cast<MetalBuffer *>(bindings.buffers[copy.source.index].Get());
                auto *destination = static_cast<MetalBuffer *>(bindings.buffers[copy.destination.index].Get());
                plan.steps.emplace_back(MetalCopyBufferStep{source, destination, copy.size, copy.sourceOffset, copy.destinationOffset});
                return {};
            }
            std::optional<FrameError> Compile(const BufferImageCopyPass &copy)
            {
                auto      *buffer = static_cast<MetalBuffer *>(bindings.buffers[copy.buffer.index].Get());
                auto      *image  = static_cast<MetalImage *>(bindings.images[copy.image.index].Get());
                const bool upload = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
                if (!image->GetDescriptor().usage.TestBit(upload ? ImageUsageFlagBit::TRANSFER_DST : ImageUsageFlagBit::TRANSFER_SRC))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal image copy lacks declared transfer usage");
                plan.steps.emplace_back(MetalCopyImageStep{buffer, image, copy.region, upload});
                return {};
            }
            std::optional<FrameError> Compile(const ClearImagePass &clear)
            {
                auto       *image   = static_cast<MetalImage *>(bindings.images[clear.image.index].Get());
                const auto &desc    = data.images[clear.image.index].descriptor;
                const bool  isDepth = desc.format == PixelFormat::D32;
                if (isDepth ? !desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL) : !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal clear target lacks required attachment usage");
                for (uint32_t layer = clear.range.baseLayer; layer < clear.range.baseLayer + clear.range.layers; ++layer) {
                    for (uint32_t mip = clear.range.baseLevel; mip < clear.range.baseLevel + clear.range.levels; ++mip) {
                        auto *view = (mip || layer || desc.mipLevels > 1 || desc.arrayLayers > 1)
                                         ? MakeView(image, mip, 1, layer, 1, plan.views)
                                         : image;
                        if (!view)
                            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal clear view creation failed");
                        MetalRasterStep step;
                        step.extent = {std::max(1u, desc.extent.width >> mip), std::max(1u, desc.extent.height >> mip)};
                        if (isDepth) {
                            step.depth                         = view;
                            step.depthLoad                     = LoadOp::CLEAR;
                            step.depthStore                    = StoreOp::STORE;
                            step.depthClear                    = ClearValue(0.f, 0.f, 0.f, 0.f);
                            step.depthClear.depthStencil.depth = clear.depth;
                        } else {
                            step.colorCount = 1;
                            step.colors[0]  = {view, LoadOp::CLEAR, StoreOp::STORE, clear.color};
                        }
                        plan.steps.emplace_back(std::move(step));
                    }
                }
                return {};
            }
            std::optional<FrameError> CompileRenderPass(const PlannedRenderPass &rp)
            {
                for (const auto &sub : rp.subpasses) {
                    if (sub.depthResolveAttachment != UINT32_MAX && !allowDepthStencilResolve) {
                        return MakeError(FrameErrorCode::UNSUPPORTED, "Metal device or backend config does not support depth/stencil MSAA resolve");
                    }
                }

                MetalRasterStep step;
                step.colorCount = rp.colorAttachmentCount;
                step.extent     = rp.extent;

                std::vector<uint8_t>  localWrittenAsColor;
                std::vector<uint8_t> &writtenAsColor = writtenAsColorScratch ? *writtenAsColorScratch : localWrittenAsColor;
                writtenAsColor.assign(rp.colorAttachmentCount, 0u);
                for (const auto &sub : rp.subpasses)
                    for (const uint32_t u : sub.colorAttachments)
                        if (u != UINT32_MAX)
                            writtenAsColor[u] = 1u;

                AttachmentFormat unionFormat{};
                unionFormat.numColors   = rp.colorAttachmentCount;
                unionFormat.sampleCount = rp.samples;

                for (uint32_t u = 0; u < rp.colorAttachmentCount; ++u) {
                    const auto &pa = rp.attachments[u];
                    if (pa.image == GraphImageHandle{}) {
                        step.colors[u]        = {};
                        unionFormat.colors[u] = PixelFormat::UNDEFINED;
                        continue;
                    }
                    const auto &desc = pa.image.index < bindings.effectiveImageDescriptors.size() ? bindings.effectiveImageDescriptors[pa.image.index]
                                                                                                  : data.images[pa.image.index].descriptor;
                    if (writtenAsColor[u] && !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal color target lacks RENDER_TARGET usage");
                    if (pa.usedAsInput && !desc.usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT) &&
                        !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal input attachment lacks required usage");
                    auto *base = static_cast<MetalImage *>(bindings.images[pa.image.index].Get());
                    auto *view = (pa.view.mip || pa.view.layer) ? MakeView(base, pa.view.mip, 1, pa.view.layer, 1, plan.views) : base;
                    if (!view)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal color view creation failed");
                    step.colors[u]        = {view, pa.load, pa.store, pa.clear};
                    unionFormat.colors[u] = desc.format;
                }

                const auto &tailSub = rp.subpasses.back();
                for (size_t i = 0; i < tailSub.colorAttachments.size(); ++i) {
                    const uint32_t u    = tailSub.colorAttachments[i];
                    const uint32_t rIdx = tailSub.colorResolveAttachments[i];
                    if (u == UINT32_MAX || rIdx == UINT32_MAX)
                        continue;
                    const auto &ra          = rp.attachments[rIdx];
                    auto       *resolveBase = static_cast<MetalImage *>(bindings.images[ra.image.index].Get());
                    step.resolves.colors[u] =
                        (ra.view.mip || ra.view.layer) ? MakeView(resolveBase, ra.view.mip, 1, ra.view.layer, 1, plan.views) : resolveBase;
                    if (!step.resolves.colors[u])
                        return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal color resolve view creation failed");
                }

                uint32_t depthAttIdx = UINT32_MAX;
                for (uint32_t a = rp.colorAttachmentCount; a < rp.attachments.size(); ++a) {
                    if (rp.attachments[a].isDepth && !rp.attachments[a].isResolve) {
                        depthAttIdx = a;
                        break;
                    }
                }
                if (depthAttIdx != UINT32_MAX) {
                    const auto &da   = rp.attachments[depthAttIdx];
                    const auto &desc = data.images[da.image.index].descriptor;
                    if (!desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL))
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal depth target lacks DEPTH_STENCIL usage");
                    auto *depthBase = static_cast<MetalImage *>(bindings.images[da.image.index].Get());
                    step.depth      = (da.view.mip || da.view.layer) ? MakeView(depthBase, da.view.mip, 1, da.view.layer, 1, plan.views) : depthBase;
                    if (!step.depth)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal depth view creation failed");
                    step.depthReadOnly = da.isReadOnly;
                    step.depthLoad     = da.isReadOnly ? LoadOp::LOAD : da.load;
                    // Metal has no STORE_OP_NONE; preserve da.store so downstream reads/exports never see DONT_CARE.
                    step.depthStore    = da.store;
                    step.depthClear    = ClearValue(0.f, 0.f, 0.f, 0.f);
                    step.depthClear.depthStencil.depth = da.depthClear;
                    unionFormat.depthStencil           = desc.format;

                    if (tailSub.depthResolveAttachment != UINT32_MAX) {
                        if (!allowDepthStencilResolve) {
                            return MakeError(FrameErrorCode::UNSUPPORTED,
                                             "Metal device or backend config does not support depth/stencil MSAA resolve");
                        }
                        const auto &ra = rp.attachments[tailSub.depthResolveAttachment];
                        if ((ra.depthResolveMode == DepthResolveMode::MINIMUM &&
                             (depthResolveModeMask & static_cast<uint8_t>(DepthResolveModeFlagBit::MINIMUM)) == 0u) ||
                            (ra.depthResolveMode == DepthResolveMode::MAXIMUM &&
                             (depthResolveModeMask & static_cast<uint8_t>(DepthResolveModeFlagBit::MAXIMUM)) == 0u)) {
                            return MakeError(FrameErrorCode::UNSUPPORTED, "Metal depth resolve mode is unsupported");
                        }
                        step.resolves.depthMaximum = ra.depthResolveMode == DepthResolveMode::MAXIMUM;
                        auto *resolveBase          = static_cast<MetalImage *>(bindings.images[ra.image.index].Get());
                        step.resolves.depth =
                            (ra.view.mip || ra.view.layer) ? MakeView(resolveBase, ra.view.mip, 1, ra.view.layer, 1, plan.views) : resolveBase;
                        if (!step.resolves.depth)
                            return MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal depth resolve view creation failed");
                    }
                }

                SampledDepthCopies           sampledDepthCopies;
                std::set<const MetalImage *> refreshedCopies;
                for (const auto &sub : rp.subpasses) {
                    const auto                                 &raster = std::get<FrameRasterPass>(data.passes[sub.logicalPass]);
                    uint32_t                                    activeColorMask = 0;
                    std::array<uint32_t, MAX_COLOR_ATTACHMENTS> colorSourceIndices{};
                    colorSourceIndices.fill(UINT32_MAX);
                    for (size_t loc = 0; loc < sub.colorAttachments.size(); ++loc) {
                        const uint32_t u = sub.colorAttachments[loc];
                        if (u == UINT32_MAX)
                            continue;
                        activeColorMask |= (1u << u);
                        if (loc < sub.colorAttachmentSources.size())
                            colorSourceIndices[u] = sub.colorAttachmentSources[loc];
                    }
                    if (auto error = ResolveDraws(*device, data, bindings, resolved, raster, unionFormat, activeColorMask, colorSourceIndices,
                                                  sub.depthAttachment != UINT32_MAX, sub.depthReadOnly, plan.views, plan.pinnedSamplers, plan.steps,
                                                  step.draws, device->GetFramePipelineCache(), groupCache, sampledDepthCopies, refreshedCopies,
                                                  bindingGroupCacheHits, bindingGroupCacheMisses))
                        return error;
                }
                plan.steps.emplace_back(std::move(step));
                return {};
            }
            std::optional<FrameError> Compile(const FrameRasterPass &)
            {
                return MakeError(FrameErrorCode::INVALID_STATE, "Metal raster passes compile via PlannedRenderPass");
            }
            std::optional<FrameError> Compile(const FrameComputePass &compute)
            {
                const auto computeBindings = ResolveComputeBindings(compute);
                if (const auto error = ValidateComputeInputs(*device, compute, bindings, resolved))
                    return *error;
                auto       *rawShader = resolved.FindShader(compute.shader);
                const auto *mtlShader = static_cast<const MetalShader *>(rawShader);
                MetalComputeStep step;
                step.pushConstants    = compute.pushConstants;
                step.pushConstantSlot = mtlShader->GetPushConstantSlot(2);
                step.pushConstantSize = mtlShader->GetPushConstantSize();
                if (const auto *direct = std::get_if<CmdDispatch>(&compute.dispatch)) {
                    step.groupsX = direct->x;
                    step.groupsY = direct->y;
                    step.groupsZ = direct->z;
                } else {
                    const auto &arguments = std::get<ComputeIndirectDispatch>(compute.dispatch).arguments;
                    step.indirectBuffer   = static_cast<MetalBuffer *>(bindings.buffers[arguments.buffer.index].Get());
                    step.indirectOffset   = arguments.offset;
                }
                ComputePipeline::Descriptor pipelineDesc{rawShader};
                auto                        cachedPipeline = device->GetFrameComputePipelineCache().Acquire(
                    FrameComputePipelineKey{compute.shader, rawShader->GetUniqueId()},
                    [&]() -> std::variant<FrameError, CounterPtr<ComputePipeline>> {
                        CounterPtr<ComputePipeline> created(device->CreatePipelineState(pipelineDesc));
                        if (!created)
                            return MakeError(FrameErrorCode::COMPILE_FAILED, "Metal compute pipeline creation failed");
                        return created;
                    });
                if (const auto *error = std::get_if<FrameError>(&cachedPipeline))
                    return *error;
                step.pipeline                                           = std::move(std::get<CounterPtr<ComputePipeline>>(cachedPipeline));
                const auto                              *pipeline       = static_cast<const MetalComputePipeline *>(step.pipeline.Get());
                const auto                               nativePipeline = (__bridge id<MTLComputePipelineState>)pipeline->GetNativeHandle();
                const auto                              &reflection     = mtlShader->GetReflection();
                const FrameBindingLookup<ShaderResource> resourceBindings(reflection.resources);
                uint64_t                                 threads = 1;
                for (const auto size : reflection.threadGroupSize) {
                    if (size > nativePipeline.maxTotalThreadsPerThreadgroup / threads)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Compute threadgroup exceeds Metal pipeline limits");
                    threads *= size;
                }
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    if (!resourceBindings.HasSet(set))
                        continue;
                    const auto *setPlan = mtlShader->GetResourceSetPlan(set);
                    if (setPlan == nullptr)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing linked Metal resource set");
                    const auto &slots = setPlan->stages[2];
                    for (const auto &binding : computeBindings.buffers) {
                        if (binding.set != set)
                            continue;
                        const auto slot = slots.buffer.find(binding.binding);
                        if (slot == slots.buffer.end())
                            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal compute buffer slot");
                        const auto alignment = pipeline->GetBufferAlignment(slot->second);
                        if (!alignment)
                            return MakeError(FrameErrorCode::UNSUPPORTED, "Metal compute buffer alignment reflection unavailable");
                        if (*alignment && (binding.range.offset % *alignment || binding.dynamicOffset % *alignment))
                            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal compute buffer offset violates native alignment");
                    }
                    const auto *logical = compute.groups[set].group.get();
                    if (!logical)
                        return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal compute binding group");
                    auto dynOffsets = ResolveComputeDynamicOffsets(compute, reflection, set);
                    if (const auto found = groupCache.find(logical); found != groupCache.end()) {
                        ++bindingGroupCacheHits;
                        if (auto error = ValidateDynamicOffsets(found->second, dynOffsets))
                            return error;
                        step.sets.push_back({found->second.table, std::move(dynOffsets)});
                        continue;
                    }
                    ++bindingGroupCacheMisses;
                    CachedMetalDirectGroup materialized;
                    materialized.table = std::make_shared<MetalDirectBindingTable>();

                    std::map<uint32_t, const FrameBufferBinding *> bufMap;
                    for (const auto &b : computeBindings.buffers)
                        if (b.set == set)
                            bufMap.emplace(b.binding, &b);
                    std::map<uint32_t, const FrameImageBinding *> imgMap;
                    for (const auto &img : computeBindings.images)
                        if (img.set == set)
                            imgMap.emplace(img.binding, &img);
                    std::map<uint32_t, const RasterSamplerBinding *> smpMap;
                    for (const auto &smp : computeBindings.samplers)
                        if (smp.set == set)
                            smpMap.emplace(smp.binding, &smp);

                    std::vector<const ShaderResource *> setResources;
                    for (const auto &res : reflection.resources)
                        if (res.set == set)
                            setResources.push_back(&res);
                    std::sort(setResources.begin(), setResources.end(),
                              [](const ShaderResource *a, const ShaderResource *b) { return a->binding < b->binding; });

                    for (const ShaderResource *resPtr : setResources) {
                        const auto &res = *resPtr;
                        if (res.descriptorArray || res.count != 1)
                            return MakeError(FrameErrorCode::UNSUPPORTED, "Unsupported Metal compute descriptor array");
                        if (IsMetalBufferResource(res.type)) {
                            const auto foundBuf = bufMap.find(res.binding);
                            if (foundBuf == bufMap.end())
                                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal compute buffer binding");
                            const auto &b             = *foundBuf->second;
                            auto       *buf           = static_cast<MetalBuffer *>(bindings.buffers[b.range.buffer.index].Get());
                            uint64_t    resolvedRange = 0;
                            uint32_t    alignment     = 1;
                            if (auto error = ValidateDirectBuffer(*device, *mtlShader, set, res, buf, b.range.offset, b.range.size, resolvedRange,
                                                                  alignment))
                                return error;
                            const bool dynamic =
                                res.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC || res.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                            uint32_t dynIdx = UINT32_MAX;
                            if (dynamic) {
                                dynIdx = static_cast<uint32_t>(materialized.dynamicMeta.size());
                                materialized.dynamicMeta.push_back({res.binding, b.range.offset, resolvedRange, buf->GetSize(), alignment});
                            }
                            if (const auto slot = slots.buffer.find(res.binding); slot != slots.buffer.end())
                                materialized.table->buffers.push_back({2u, slot->second, buf, b.range.offset, dynIdx});
                        } else if (IsMetalTextureResource(res.type)) {
                            const auto foundImg = imgMap.find(res.binding);
                            if (foundImg == imgMap.end())
                                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Missing Metal compute image binding");
                            const auto &binding  = *foundImg->second;
                            auto       *base     = static_cast<MetalImage *>(bindings.images[binding.image.index].Get());
                            const auto &desc     = data.images[binding.image.index].descriptor;
                            const bool  storage  = res.type == ShaderResourceType::STORAGE_IMAGE;
                            const auto  resolvedView = ResolveFrameImageView(binding, desc, storage);
                            if (const auto *error = std::get_if<FrameError>(&resolvedView))
                                return *error;
                            const auto &range = std::get<RasterImageView>(resolvedView);
                            auto       *view =
                                (range.baseMip || range.mipCount != desc.mipLevels || range.baseLayer || range.layerCount != desc.arrayLayers ||
                                 (range.type == ImageViewType::VIEW_2D_ARRAY && desc.arrayLayers == 1))
                                    ? MakeView(base, range.baseMip, range.mipCount, range.baseLayer, range.layerCount, plan.views, range.type)
                                    : base;
                            if (!view)
                                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal compute image view creation failed");
                            if (auto error = ValidateDirectTexture(*device, res, view, storage))
                                return error;
                            if (const auto slot = slots.texture.find(res.binding); slot != slots.texture.end())
                                materialized.table->textures.push_back({2u, slot->second, view});
                        } else if (res.type == ShaderResourceType::SAMPLER) {
                            const auto foundSmp   = smpMap.find(res.binding);
                            auto      *rawSampler = foundSmp != smpMap.end() ? resolved.FindSampler(foundSmp->second->sampler) : nullptr;
                            if (foundSmp == smpMap.end() || res.sampler != ShaderSamplerType::REGULAR || !rawSampler ||
                                rawSampler->GetDevice() != device)
                                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Invalid Metal compute sampler binding");
                            auto *smp = static_cast<MetalSampler *>(rawSampler);
                            if (!smp->GetNativeHandle())
                                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal compute sampler has no native state");
                            plan.pinnedSamplers.emplace_back(smp);
                            if (const auto slot = slots.sampler.find(res.binding); slot != slots.sampler.end())
                                materialized.table->samplers.push_back({2u, slot->second, smp});
                        }
                    }
                    if (auto error = ValidateDynamicOffsets(materialized, dynOffsets))
                        return error;
                    auto table = materialized.table;
                    groupCache.emplace(logical, std::move(materialized));
                    step.sets.push_back({std::move(table), std::move(dynOffsets)});
                }
                plan.steps.emplace_back(std::move(step));
                return {};
            }

        private:
            MetalDevice                     *device;
            const FrameGraphData            &data;
            const FrameResourceBindings     &bindings;
            const ResolvedFrameGraphHandles &resolved;
            MetalFrameEncoder               &plan;
            const bool                       allowDepthStencilResolve = false;
            const uint8_t                    depthResolveModeMask     = 0u;
            std::vector<uint8_t>            *writtenAsColorScratch    = nullptr;
            uint64_t                         bindingGroupCacheHits    = 0u;
            uint64_t                         bindingGroupCacheMisses  = 0u;
            MetalBindingCache                groupCache;
        };
    } // namespace

    MetalCompileResult MetalFrameCompiler::Compile(std::shared_ptr<const FrozenFrameGraph> graph,
                                                   const ResolvedFrameGraphHandles        &resolved,
                                                   const FrameGraphAnalysis               &semantic,
                                                   const BackendCapabilities              *backendCaps,
                                                   std::shared_ptr<MetalEncoderPool>       encoderPool,
                                                   MetalFrameCompilerScratch              *scratch)
    {
        if (!graph)
            return MakeError(FrameErrorCode::INVALID_ARGUMENT, "FrozenFrameGraph is null");
        if (semantic.livePasses.empty() && semantic.usedBuffers.empty() && semantic.usedImages.empty())
            return FrameNoWork{};
        const auto &data = graph->GetData();
        if (const auto error =
                ValidateFrameFormatFeatures(data, semantic, [&](PixelFormat format) { return device.GetFormatFeatureFlags(format); }))
            return *error;

        const auto           &caps = device.GetCapability();
        RenderPassMergePolicy metalPolicy{};
        metalPolicy.allowPassClustering             = true;
        metalPolicy.allowSubpassMerge               = true;
        metalPolicy.allowInputAttachments           = caps.supportsTileLocalRead;
        metalPolicy.allowDepthInputAttachment       = caps.supportsDepthTileLocalRead;
        metalPolicy.allowIndependentOutputRemapping = false;
        metalPolicy.allowSparseColorSlots           = true;
        metalPolicy.allowTailResolveMerge           = true;
        metalPolicy.supportsMemoryless              = caps.supportsMemoryless;
        metalPolicy.elideDeadTransientStores        = true;
        metalPolicy.maxColorAttachments             = MAX_COLOR_ATTACHMENTS;
        metalPolicy.maxTotalAttachments             = MAX_COLOR_ATTACHMENTS * 2 + 2;
        metalPolicy.maxTileColorBytesPerPixel       = caps.maxTileColorBytesPerPixel;
        auto planned = PlanRenderPasses(data, semantic, metalPolicy);
        if (auto *error = std::get_if<FrameError>(&planned))
            return std::move(*error);
        const auto &rpPlan = std::get<RenderPassPlan>(planned);

        FrameTransientAcquireHints hints{rpPlan.scheduledBufferLifetimes, rpPlan.scheduledImageLifetimes, rpPlan.memorylessImages,
                                         rpPlan.transientInputAttachmentImages};
        auto acquired = device.GetTransientPool().Acquire(data, semantic, &hints, &resolved);
        if (auto *error = std::get_if<FrameError>(&acquired))
            return *error;
        auto bindings = std::move(std::get<FrameResourceBindings>(acquired));

        for (auto index : semantic.usedBuffers) {
            auto *buffer = bindings.buffers[index].Get();
            if (!buffer || buffer->GetDevice() != &device || buffer->GetSize() != data.buffers[index].size)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame buffer owner or size mismatch");
        }
        for (auto index : semantic.usedImages) {
            auto *image = bindings.images[index].Get();
            if (!image || image->GetDevice() != &device)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame image owner mismatch");
            const auto  native = (__bridge id<MTLTexture>)static_cast<MetalImage *>(image)->GetNativeHandle();
            const auto &desc   = index < bindings.effectiveImageDescriptors.size() ? bindings.effectiveImageDescriptors[index]
                                                                                   : data.images[index].descriptor;
            const auto  usage  = ToMetalTextureUsage(desc.usage);
            if (!native || native.pixelFormat != ToMetalPixelFormat(desc.format) || native.textureType != ToMetalTextureType(desc) ||
                native.width != desc.extent.width || native.height != desc.extent.height || native.depth != desc.extent.depth ||
                native.mipmapLevelCount != desc.mipLevels || native.arrayLength != desc.arrayLayers ||
                native.sampleCount != ToMetalSampleCount(desc.samples) || (native.usage & usage) != usage)
                return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame image descriptor does not match native storage");
            if (data.images[index].descriptor.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                return MakeError(FrameErrorCode::UNSUPPORTED, "Transient image usage flag is unsupported");
            auto validUsage = [&](ImageLayout state) {
                return state == ImageLayout::SHADER_READ_ONLY  ? desc.usage.TestBit(ImageUsageFlagBit::SAMPLED)
                       : state == ImageLayout::COLOR_ATTACHMENT ? desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET)
                       : (state == ImageLayout::DEPTH_STENCIL_ATTACHMENT || state == ImageLayout::DEPTH_STENCIL_READ_ONLY)
                           ? desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL)
                       : state == ImageLayout::TRANSFER_SRC ? desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_SRC)
                       : state == ImageLayout::TRANSFER_DST ? desc.usage.TestBit(ImageUsageFlagBit::TRANSFER_DST)
                                                            : true;
            };
            const auto subresourceCount = desc.mipLevels * desc.arrayLayers;
            for (uint32_t s = 0; s < subresourceCount; ++s) {
                if (!validUsage(data.images[index].initial.At(s)) || !validUsage(data.images[index].final.At(s)))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame image boundary layout lacks required usage");
            }
        }

        for (const auto index : rpPlan.scheduledPasses) {
            for (const auto &use : semantic.passResourceUses[index].buffers)
                if (!bindings.buffers[use.range.buffer.index]->GetDescriptor().usage.TestBit(FrameBufferUseUsage(use.kind)))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame buffer usage does not match the declared resource use");
            for (const auto &use : semantic.passResourceUses[index].images) {
                if (use.kind == FrameImageUseKind::SAMPLED && !bindings.images[use.image.index]->GetDescriptor().usage.TestBit(ImageUsageFlagBit::SAMPLED))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame image lacks SAMPLED usage");
                if (use.kind == FrameImageUseKind::STORAGE && !bindings.images[use.image.index]->GetDescriptor().usage.TestBit(ImageUsageFlagBit::STORAGE))
                    return MakeError(FrameErrorCode::INVALID_ARGUMENT, "Metal frame image lacks STORAGE usage");
            }
        }

        auto plan                  = std::make_unique<MetalCompiledFrame>();
        plan->livePasses           = rpPlan.scheduledPasses;
        plan->finalImageContents   = semantic.finalImageContents;
        plan->mergedRenderPasses   = rpPlan.mergedRenderPasses;
        plan->mergedSubpasses      = rpPlan.mergedSubpasses;
        plan->memorylessImages     = rpPlan.memorylessImageCount;
        plan->memorylessSavedBytes = rpPlan.memorylessSavedBytes;
        plan->elidedStoreOps       = rpPlan.elidedStoreOps;
        plan->encoderPool          = encoderPool;
        plan->encoder              = encoderPool ? encoderPool->Acquire() : std::make_unique<MetalFrameEncoder>();

        const bool allowDepthStencilResolve =
            device.SupportsDepthStencilResolve() && (backendCaps == nullptr || backendCaps->supportsDepthStencilResolve);
        const uint8_t depthResolveModeMask =
            backendCaps != nullptr ? backendCaps->supportedDepthResolveModeMask : device.GetSupportedDepthResolveModeMask();

        MetalPassCompiler     compiler(&device, data, bindings, resolved, *plan->encoder, allowDepthStencilResolve,
                                       depthResolveModeMask, scratch ? &scratch->writtenAsColor : nullptr);
        std::vector<uint32_t> localBufFirst;
        std::vector<uint32_t> localBufLast;
        std::vector<uint32_t> localImgFirst;
        std::vector<uint32_t> localImgLast;
        auto                 &bufferRootFirstStep = scratch ? scratch->bufferRootFirstStep : localBufFirst;
        auto                 &bufferRootLastStep  = scratch ? scratch->bufferRootLastStep : localBufLast;
        auto                 &imageRootFirstStep  = scratch ? scratch->imageRootFirstStep : localImgFirst;
        auto                 &imageRootLastStep   = scratch ? scratch->imageRootLastStep : localImgLast;
        bufferRootFirstStep.assign(data.buffers.size(), UINT32_MAX);
        bufferRootLastStep.assign(data.buffers.size(), UINT32_MAX);
        imageRootFirstStep.assign(data.images.size(), UINT32_MAX);
        imageRootLastStep.assign(data.images.size(), UINT32_MAX);
        auto                  recordStepSpan = [&](uint32_t logicalPass, uint32_t firstStep, uint32_t lastStep) {
            for (const auto &use : semantic.passResourceUses[logicalPass].buffers) {
                const uint32_t root       = bindings.bufferBacking[use.range.buffer.index];
                bufferRootFirstStep[root] = std::min(bufferRootFirstStep[root], firstStep);
                bufferRootLastStep[root]  = bufferRootLastStep[root] == UINT32_MAX ? lastStep : std::max(bufferRootLastStep[root], lastStep);
            }
            for (const auto &use : semantic.passResourceUses[logicalPass].images) {
                const uint32_t root      = bindings.imageBacking[use.image.index];
                imageRootFirstStep[root] = std::min(imageRootFirstStep[root], firstStep);
                imageRootLastStep[root]  = imageRootLastStep[root] == UINT32_MAX ? lastStep : std::max(imageRootLastStep[root], lastStep);
            }
        };
        for (const auto &plannedStep : rpPlan.steps) {
            const uint32_t firstStep = static_cast<uint32_t>(plan->encoder->steps.size());
            if (plannedStep.isRenderPass) {
                const auto &rp = rpPlan.renderPasses[plannedStep.index];
                if (auto error = compiler.CompileRenderPass(rp))
                    return *error;
                const uint32_t stepEnd = static_cast<uint32_t>(plan->encoder->steps.size());
                if (stepEnd == firstStep)
                    continue;
                const uint32_t lastStep = stepEnd - 1;
                for (const auto &sub : rp.subpasses)
                    recordStepSpan(sub.logicalPass, firstStep, lastStep);
            } else {
                const uint32_t index = plannedStep.index;
                if (auto error = std::visit([&](const auto &pass) { return compiler.Compile(pass); }, data.passes[index]))
                    return *error;
                const uint32_t stepEnd = static_cast<uint32_t>(plan->encoder->steps.size());
                if (stepEnd == firstStep)
                    continue;
                recordStepSpan(index, firstStep, stepEnd - 1);
            }
        }
        plan->encoder->stepSyncs.resize(plan->encoder->steps.size());
        for (const auto &dep : bindings.heapAliasDependencies) {
            const uint32_t prevRoot = dep.prevIsImage ? bindings.imageBacking[dep.prevResource] : bindings.bufferBacking[dep.prevResource];
            const uint32_t nextRoot = dep.nextIsImage ? bindings.imageBacking[dep.nextResource] : bindings.bufferBacking[dep.nextResource];
            const uint32_t prevStep = dep.prevIsImage ? imageRootLastStep[prevRoot] : bufferRootLastStep[prevRoot];
            const uint32_t nextStep = dep.nextIsImage ? imageRootFirstStep[nextRoot] : bufferRootFirstStep[nextRoot];
            if (prevStep == UINT32_MAX || nextStep == UINT32_MAX || prevStep >= nextStep)
                continue;
            uint32_t &fenceId = plan->encoder->stepSyncs[prevStep].signalFence;
            if (fenceId == UINT32_MAX)
                fenceId = plan->encoder->aliasFenceCount++;
            auto &waits = plan->encoder->stepSyncs[nextStep].waitFences;
            if (std::find(waits.begin(), waits.end(), fenceId) == waits.end())
                waits.push_back(fenceId);
        }

        plan->bindingGroupCacheHits   = compiler.GetBindingGroupCacheHits();
        plan->bindingGroupCacheMisses = compiler.GetBindingGroupCacheMisses();
        plan->resources               = std::move(bindings);
        plan->graph                   = std::move(graph);
        return plan;
    }

    std::optional<FrameError>
    MetalFrameEncoder::Encode(MetalDevice &device, MetalCommandBuffer &buffer, bool bindlessEnabled, bool useResidencySet) const
    {
        auto                     *command = &buffer;
        std::optional<FrameError> encodeError;
        command->PrepareAliasFences(aliasFenceCount);
        for (size_t stepIndex = 0; stepIndex < steps.size(); ++stepIndex) {
            if (command->GetRecordingError().code != GpuErrorCode::NONE)
                break;
            if (stepIndex < stepSyncs.size())
                command->SetStepAliasFences(stepSyncs[stepIndex].waitFences, stepSyncs[stepIndex].signalFence);
            const auto &step = steps[stepIndex];
            if (const auto *copy = std::get_if<MetalCopyBufferStep>(&step)) {
                if (copy->source == nullptr || copy->destination == nullptr || copy->source->GetDevice() != &device ||
                    copy->destination->GetDevice() != &device) {
                    command->RecordError({GpuErrorCode::INVALID_ARGUMENT});
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Invalid Metal buffer copy source or destination");
                    break;
                }
                id<MTLBuffer>        srcBuf = (__bridge id<MTLBuffer>)copy->source->GetNativeHandle();
                id<MTLBuffer>        dstBuf = (__bridge id<MTLBuffer>)copy->destination->GetNativeHandle();
                id<MTLCommandBuffer> cb     = (__bridge id<MTLCommandBuffer>)command->GetNativeHandle();
                if (srcBuf == nil || dstBuf == nil || cb == nil) {
                    command->RecordError({GpuErrorCode::INVALID_ARGUMENT});
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Metal buffer copy missing native handle");
                    break;
                }
                id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];
                if (encoder == nil) {
                    command->RecordError({GpuErrorCode::OUT_OF_MEMORY});
                    encodeError = MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal buffer copy blit encoder creation failed");
                    break;
                }
                BlitEncoderGuard encGuard(command, encoder);
                command->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Blit, (__bridge void *)encoder);
                if (copy->size > 0u) {
                    [encoder copyFromBuffer:srcBuf
                               sourceOffset:static_cast<NSUInteger>(copy->sourceOffset)
                                   toBuffer:dstBuf
                          destinationOffset:static_cast<NSUInteger>(copy->destinationOffset)
                                       size:static_cast<NSUInteger>(copy->size)];
                }
            } else if (const auto *copy = std::get_if<MetalCopyImageStep>(&step)) {
                if (copy->buffer == nullptr || copy->image == nullptr || copy->buffer->GetDevice() != &device ||
                    copy->image->GetDevice() != &device) {
                    command->RecordError({GpuErrorCode::INVALID_ARGUMENT});
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Invalid Metal image copy source or destination");
                    break;
                }
                const auto &region = copy->region;
                if (region.imageOffset.x < 0 || region.imageOffset.y < 0 || region.imageOffset.z < 0) {
                    command->RecordError({GpuErrorCode::INVALID_ARGUMENT});
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Metal image copy offset must be non-negative");
                    break;
                }
                id<MTLBuffer>        buf = (__bridge id<MTLBuffer>)copy->buffer->GetNativeHandle();
                id<MTLTexture>       tex = (__bridge id<MTLTexture>)copy->image->GetNativeHandle();
                id<MTLCommandBuffer> cb  = (__bridge id<MTLCommandBuffer>)command->GetNativeHandle();
                if (buf == nil || tex == nil || cb == nil) {
                    command->RecordError({GpuErrorCode::INVALID_ARGUMENT});
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Metal image copy missing native handle");
                    break;
                }
                id<MTLBlitCommandEncoder> encoder = [cb blitCommandEncoder];
                if (encoder == nil) {
                    command->RecordError({GpuErrorCode::OUT_OF_MEMORY});
                    encodeError = MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal image copy blit encoder creation failed");
                    break;
                }
                BlitEncoderGuard encGuard(command, encoder);
                command->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Blit, (__bridge void *)encoder);

                const MTLSize        sourceSize  = MTLSizeMake(region.imageExtent.width, region.imageExtent.height, region.imageExtent.depth);
                const MTLOrigin      imageOrigin = MTLOriginMake(static_cast<NSUInteger>(region.imageOffset.x),
                                                                 static_cast<NSUInteger>(region.imageOffset.y),
                                                                 static_cast<NSUInteger>(region.imageOffset.z));
                const uint32_t       rowLength   = region.bufferRowLength > 0 ? region.bufferRowLength : region.imageExtent.width;
                const uint32_t       imageHeight = region.bufferImageHeight > 0 ? region.bufferImageHeight : region.imageExtent.height;
                const MTLTextureType texType     = tex.textureType;
                const bool           is1D        = (texType == MTLTextureType1D || texType == MTLTextureType1DArray);
                const NSUInteger     bytesPerRow =
                    is1D ? 0u : static_cast<NSUInteger>(GetImageRowPitch(copy->image->GetPixelFormat(), rowLength));
                const NSUInteger bytesPerImage =
                    is1D ? 0u : static_cast<NSUInteger>(GetImageSlicePitch(copy->image->GetPixelFormat(), rowLength, imageHeight));
                const auto         &fmtInfo = GetImageFormatInfo(copy->image->GetPixelFormat());
                const MTLBlitOption options =
                    (fmtInfo.hasDepth && fmtInfo.hasStencil)
                        ? ((region.subRange.aspectMask.TestBit(AspectFlagBit::STENCIL_BIT) &&
                            !region.subRange.aspectMask.TestBit(AspectFlagBit::DEPTH_BIT))
                               ? MTLBlitOptionStencilFromDepthStencil
                               : MTLBlitOptionDepthFromDepthStencil)
                        : MTLBlitOptionNone;

                if (copy->upload) {
                    [encoder copyFromBuffer:buf
                               sourceOffset:static_cast<NSUInteger>(region.bufferOffset)
                          sourceBytesPerRow:bytesPerRow
                        sourceBytesPerImage:bytesPerImage
                                 sourceSize:sourceSize
                                  toTexture:tex
                           destinationSlice:static_cast<NSUInteger>(region.subRange.baseLayer)
                           destinationLevel:static_cast<NSUInteger>(region.subRange.level)
                          destinationOrigin:imageOrigin
                                    options:options];
                } else {
                    [encoder copyFromTexture:tex
                                 sourceSlice:static_cast<NSUInteger>(region.subRange.baseLayer)
                                 sourceLevel:static_cast<NSUInteger>(region.subRange.level)
                                sourceOrigin:imageOrigin
                                  sourceSize:sourceSize
                                    toBuffer:buf
                           destinationOffset:static_cast<NSUInteger>(region.bufferOffset)
                      destinationBytesPerRow:bytesPerRow
                    destinationBytesPerImage:bytesPerImage
                                     options:options];
                }
            } else if (const auto *copy = std::get_if<MetalSampledDepthCopyStep>(&step)) {
                const auto native  = (__bridge id<MTLCommandBuffer>)command->GetNativeHandle();
                auto       encoder = native != nil ? [native blitCommandEncoder] : nil;
                if (!encoder) {
                    command->RecordError({GpuErrorCode::OUT_OF_MEMORY});
                    encodeError = MakeError(FrameErrorCode::OUT_OF_MEMORY, "Metal sampled depth copy encoder creation failed");
                    break;
                }
                BlitEncoderGuard encGuard(command, encoder);
                command->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Blit, (__bridge void *)encoder);
                const auto source      = (__bridge id<MTLTexture>)copy->source->GetNativeHandle();
                const auto destination = (__bridge id<MTLTexture>)copy->destination->GetNativeHandle();
                for (uint32_t layer = 0; layer < copy->layerCount; ++layer)
                    for (uint32_t mip = 0; mip < copy->mipCount; ++mip)
                        [encoder copyFromTexture:source
                                     sourceSlice:copy->baseLayer + layer
                                     sourceLevel:copy->baseMip + mip
                                    sourceOrigin:MTLOriginMake(0, 0, 0)
                                      sourceSize:MTLSizeMake(std::max(1u, copy->extent.width >> mip), std::max(1u, copy->extent.height >> mip), 1)
                                       toTexture:destination
                                destinationSlice:layer
                                destinationLevel:mip
                               destinationOrigin:MTLOriginMake(0, 0, 0)];
            } else if (const auto *rasterPtr = std::get_if<MetalRasterStep>(&step)) {
                const auto &raster = *rasterPtr;
                auto        fail   = [&](GpuError error) {
                    command->RecordError(error);
                    encodeError = FrameError{FrameErrorCode::ENCODE_FAILED, "Metal raster encoder creation failed", error};
                };
                if (raster.colorCount > MAX_COLOR_ATTACHMENTS || (!raster.depth && raster.resolves.depth)) {
                    fail({GpuErrorCode::INVALID_ARGUMENT});
                    break;
                }
                const auto validImage = [&](const MetalImage *image) {
                    return image != nullptr && image->GetDevice() == &device && image->GetNativeHandle() != nullptr;
                };
                bool hasColorAttachment = false;
                bool attachmentsValid   = true;
                for (uint32_t i = 0; i < raster.colorCount; ++i) {
                    if (raster.colors[i].image == nullptr) {
                        if (raster.resolves.colors[i] != nullptr) {
                            attachmentsValid = false;
                            break;
                        }
                        continue;
                    }
                    hasColorAttachment = true;
                    if (!validImage(raster.colors[i].image) || (raster.resolves.colors[i] && !validImage(raster.resolves.colors[i]))) {
                        attachmentsValid = false;
                        break;
                    }
                }
                if (!attachmentsValid || (raster.colorCount > 0 && !hasColorAttachment && raster.depth == nullptr) ||
                    (raster.depth && !validImage(raster.depth)) || (raster.resolves.depth && !validImage(raster.resolves.depth))) {
                    fail({GpuErrorCode::INVALID_ARGUMENT});
                    break;
                }
                MTLRenderPassDescriptor *rpDesc = [MTLRenderPassDescriptor renderPassDescriptor];
                if (!rpDesc) {
                    fail({GpuErrorCode::OUT_OF_MEMORY});
                    break;
                }
                for (uint32_t i = 0; i < raster.colorCount; ++i) {
                    const auto &src = raster.colors[i];
                    if (src.image == nullptr)
                        continue;
                    id<MTLTexture> tex                     = (__bridge id<MTLTexture>)src.image->GetNativeHandle();
                    rpDesc.colorAttachments[i].texture     = tex;
                    rpDesc.colorAttachments[i].loadAction  = ToMetalLoadAction(src.load);
                    rpDesc.colorAttachments[i].storeAction = ToMetalStoreAction(src.store);
                    if (raster.resolves.colors[i]) {
                        rpDesc.colorAttachments[i].resolveTexture = (__bridge id<MTLTexture>)raster.resolves.colors[i]->GetNativeHandle();
                        rpDesc.colorAttachments[i].storeAction =
                            src.store == StoreOp::STORE ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
                    }
                    if (src.load == LoadOp::CLEAR) {
                        const auto &c                         = src.clear.color;
                        rpDesc.colorAttachments[i].clearColor = MTLClearColorMake(c.float32[0], c.float32[1], c.float32[2], c.float32[3]);
                    }
                }
                if (raster.depth != nullptr) {
                    id<MTLTexture> dsTex   = (__bridge id<MTLTexture>)raster.depth->GetNativeHandle();
                    const auto    &fmtInfo = GetImageFormatInfo(raster.depth->GetPixelFormat());
                    if (fmtInfo.hasDepth) {
                        rpDesc.depthAttachment.texture     = dsTex;
                        rpDesc.depthAttachment.loadAction  = ToMetalLoadAction(raster.depthLoad);
                        rpDesc.depthAttachment.storeAction = ToMetalStoreAction(raster.depthStore);
                        if (raster.resolves.depth) {
                            rpDesc.depthAttachment.resolveTexture = (__bridge id<MTLTexture>)raster.resolves.depth->GetNativeHandle();
                            rpDesc.depthAttachment.storeAction    = raster.depthStore == StoreOp::STORE ? MTLStoreActionStoreAndMultisampleResolve
                                                                                                        : MTLStoreActionMultisampleResolve;
                            rpDesc.depthAttachment.depthResolveFilter =
                                raster.resolves.depthMaximum ? MTLMultisampleDepthResolveFilterMax : MTLMultisampleDepthResolveFilterMin;
                        }
                        if (raster.depthLoad == LoadOp::CLEAR) {
                            rpDesc.depthAttachment.clearDepth = raster.depthClear.depthStencil.depth;
                        }
                    }
                    if (fmtInfo.hasStencil) {
                        rpDesc.stencilAttachment.texture     = dsTex;
                        rpDesc.stencilAttachment.loadAction  = MTLLoadActionDontCare;
                        rpDesc.stencilAttachment.storeAction = MTLStoreActionDontCare;
                    }
                }
                id<MTLCommandBuffer>        cb        = (__bridge id<MTLCommandBuffer>)command->GetNativeHandle();
                id<MTLRenderCommandEncoder> nativeEnc = cb != nil ? [cb renderCommandEncoderWithDescriptor:rpDesc] : nil;
                if (!nativeEnc) {
                    fail({GpuErrorCode::OUT_OF_MEMORY});
                    break;
                }
                RenderEncoderGuard encGuard(command, nativeEnc);
                command->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Render, (__bridge void *)nativeEnc);
                if (const auto err = command->GetRecordingError(); err.code != GpuErrorCode::NONE) {
                    encodeError = FrameError{FrameErrorCode::ENCODE_FAILED, "Metal raster encoder creation failed", err};
                    break;
                }
                if (raster.extent.width > 0 && raster.extent.height > 0) {
                    MTLViewport vp;
                    vp.originX = 0.0;
                    vp.originY = 0.0;
                    vp.width   = raster.extent.width;
                    vp.height  = raster.extent.height;
                    vp.znear   = 0.0;
                    vp.zfar    = 1.0;
                    [nativeEnc setViewport:vp];
                    MTLScissorRect sc;
                    sc.x      = 0;
                    sc.y      = 0;
                    sc.width  = raster.extent.width;
                    sc.height = raster.extent.height;
                    [nativeEnc setScissorRect:sc];
                }
                if (bindlessEnabled) {
                    if (const auto *bindless = device.GetBindlessTable(); bindless && bindless->GetCapability() != BindlessCapability::NONE) {
                        if (void *resHandle = bindless->GetResourceTableBuffer(); resHandle != nullptr) {
                            id<MTLBuffer> resBuf = (__bridge id<MTLBuffer>)resHandle;
                            [nativeEnc setVertexBuffer:resBuf offset:0 atIndex:METAL_BINDLESS_VS_RESOURCE_BUFFER_SLOT];
                            [nativeEnc setFragmentBuffer:resBuf offset:0 atIndex:METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT];
                        }
                        if (void *smpHandle = bindless->GetSamplerTableBuffer(); smpHandle != nullptr) {
                            id<MTLBuffer> smpBuf = (__bridge id<MTLBuffer>)smpHandle;
                            [nativeEnc setVertexBuffer:smpBuf offset:0 atIndex:METAL_BINDLESS_VS_SAMPLER_BUFFER_SLOT];
                            [nativeEnc setFragmentBuffer:smpBuf offset:0 atIndex:METAL_BINDLESS_FS_CS_SAMPLER_BUFFER_SLOT];
                        }
                        void    *excluded[MAX_COLOR_ATTACHMENTS * 4 + 4]{};
                        uint32_t excludedCount = 0u;
                        auto     addExcluded   = [&](MetalImage *img) {
                            if (!img)
                                return;
                            void *handle = img->GetNativeHandle();
                            if (!handle)
                                return;
                            if (excludedCount < std::size(excluded))
                                excluded[excludedCount++] = handle;
                            id<MTLTexture> tex = (__bridge id<MTLTexture>)handle;
                            if (id<MTLTexture> parent = [tex parentTexture]; parent != nil && excludedCount < std::size(excluded))
                                excluded[excludedCount++] = (__bridge void *)parent;
                        };
                        for (uint32_t i = 0; i < raster.colorCount; ++i) {
                            addExcluded(raster.colors[i].image);
                            addExcluded(raster.resolves.colors[i]);
                        }
                        addExcluded(raster.depth);
                        addExcluded(raster.resolves.depth);
                        bindless->EncodeResidency((__bridge void *)nativeEnc, true, std::span<void *const>(excluded, excludedCount), useResidencySet);
                    }
                }
                const MetalGraphicsPipeline *boundPipeline = nullptr;
                bool                         hasScissor    = false;
                Rect2D                       boundScissor{};
                struct BoundBuffer {
                    void      *handle = nullptr;
                    NSUInteger offset = 0;
                };
                std::array<std::array<BoundBuffer, METAL_MAX_BUFFER_SLOTS>, 2> boundBuffers{};
                std::array<std::array<void *, METAL_MAX_TEXTURE_SLOTS>, 2>     boundTextures{};
                std::array<std::array<void *, METAL_MAX_SAMPLER_SLOTS>, 2>     boundSamplers{};

                for (const auto &draw : raster.draws) {
                    if (draw.pipeline.Get() != static_cast<const GraphicsPipeline *>(boundPipeline)) {
                        if (draw.pipeline == nullptr || draw.pipeline->GetDevice() != &device) {
                            encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Invalid Metal graphics pipeline or device mismatch");
                            break;
                        }
                        const auto *mtlPso = static_cast<const MetalGraphicsPipeline *>(draw.pipeline.Get());
                        [nativeEnc setRenderPipelineState:(__bridge id<MTLRenderPipelineState>)mtlPso->GetNativeHandle()];
                        if (void *dss = mtlPso->GetDepthStencilState(); dss != nullptr) {
                            [nativeEnc setDepthStencilState:(__bridge id<MTLDepthStencilState>)dss];
                            uint32_t refFront = 0, refBack = 0;
                            mtlPso->GetStencilReference(refFront, refBack);
                            [nativeEnc setStencilFrontReferenceValue:refFront backReferenceValue:refBack];
                        }
                        [nativeEnc setCullMode:ToMetalCullMode(mtlPso->GetCullMode())];
                        [nativeEnc setFrontFacingWinding:ToMetalWinding(mtlPso->GetFrontFace())];
                        [nativeEnc setTriangleFillMode:ToMetalFillMode(mtlPso->GetPolygonMode())];
                        [nativeEnc setDepthClipMode:mtlPso->GetDepthClamp() ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
                        float biasConstant = 0.f, biasClamp = 0.f, biasSlope = 0.f;
                        if (mtlPso->GetDepthBias(biasConstant, biasClamp, biasSlope)) {
                            [nativeEnc setDepthBias:biasConstant slopeScale:biasSlope clamp:biasClamp];
                        } else {
                            [nativeEnc setDepthBias:0.f slopeScale:0.f clamp:0.f];
                        }
                        boundPipeline = mtlPso;
                    }
                    const auto scissor = draw.scissor.extent.width && draw.scissor.extent.height ? draw.scissor : Rect2D{{0, 0}, raster.extent};
                    if (!hasScissor || scissor.offset.x != boundScissor.offset.x || scissor.offset.y != boundScissor.offset.y ||
                        scissor.extent.width != boundScissor.extent.width || scissor.extent.height != boundScissor.extent.height) {
                        MTLScissorRect sc;
                        sc.x      = static_cast<NSUInteger>(scissor.offset.x);
                        sc.y      = static_cast<NSUInteger>(scissor.offset.y);
                        sc.width  = static_cast<NSUInteger>(scissor.extent.width);
                        sc.height = static_cast<NSUInteger>(scissor.extent.height);
                        [nativeEnc setScissorRect:sc];
                        boundScissor = scissor;
                        hasScissor   = true;
                    }
                    for (const auto &set : draw.sets) {
                        const auto &table = *set.table;
                        for (const auto &b : table.buffers) {
                            void            *handle = b.buffer->GetNativeHandle();
                            const NSUInteger offset = static_cast<NSUInteger>(
                                b.offset + (b.dynamicOffsetIndex != UINT32_MAX ? set.dynamicOffsets[b.dynamicOffsetIndex] : 0u));
                            auto &cached = boundBuffers[b.stage][b.slot];
                            if (cached.handle != handle || cached.offset != offset) {
                                id<MTLBuffer> mtlBuf = (__bridge id<MTLBuffer>)handle;
                                if (b.stage == 0)
                                    [nativeEnc setVertexBuffer:mtlBuf offset:offset atIndex:b.slot];
                                else
                                    [nativeEnc setFragmentBuffer:mtlBuf offset:offset atIndex:b.slot];
                                cached = {handle, offset};
                            }
                        }
                        for (const auto &t : table.textures) {
                            void *handle = t.image->GetNativeHandle();
                            if (boundTextures[t.stage][t.slot] != handle) {
                                id<MTLTexture> mtlTex = (__bridge id<MTLTexture>)handle;
                                if (t.stage == 0)
                                    [nativeEnc setVertexTexture:mtlTex atIndex:t.slot];
                                else
                                    [nativeEnc setFragmentTexture:mtlTex atIndex:t.slot];
                                boundTextures[t.stage][t.slot] = handle;
                            }
                        }
                        for (const auto &s : table.samplers) {
                            void *handle = s.sampler->GetNativeHandle();
                            if (boundSamplers[s.stage][s.slot] != handle) {
                                id<MTLSamplerState> mtlSmp = (__bridge id<MTLSamplerState>)handle;
                                if (s.stage == 0)
                                    [nativeEnc setVertexSamplerState:mtlSmp atIndex:s.slot];
                                else
                                    [nativeEnc setFragmentSamplerState:mtlSmp atIndex:s.slot];
                                boundSamplers[s.stage][s.slot] = handle;
                            }
                        }
                    }
                    if (draw.pushConstantSize > 0) {
                        if (draw.pushConstantSlots[0] != UINT32_MAX && draw.pushConstantSlots[0] < METAL_MAX_BUFFER_SLOTS) {
                            [nativeEnc setVertexBytes:draw.pushConstants.data.data()
                                               length:draw.pushConstantSize
                                              atIndex:draw.pushConstantSlots[0]];
                            boundBuffers[0][draw.pushConstantSlots[0]] = {nullptr, 0};
                        }
                        if (draw.pushConstantSlots[1] != UINT32_MAX && draw.pushConstantSlots[1] < METAL_MAX_BUFFER_SLOTS) {
                            [nativeEnc setFragmentBytes:draw.pushConstants.data.data()
                                                 length:draw.pushConstantSize
                                                atIndex:draw.pushConstantSlots[1]];
                            boundBuffers[1][draw.pushConstantSlots[1]] = {nullptr, 0};
                        }
                    }
                    SKY_ASSERT(draw.vertexBuffers.size() <= MAX_VERTEX_BINDINGS);
                    for (uint32_t i = 0; i < draw.vertexBuffers.size(); ++i) {
                        const Buffer *rawBuf = draw.vertexBuffers[i].buffer;
                        if (rawBuf == nullptr || rawBuf->GetDevice() != &device) {
                            encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Invalid Metal vertex buffer or device mismatch");
                            break;
                        }
                        id<MTLBuffer> mtlBuf = (__bridge id<MTLBuffer>)static_cast<const MetalBuffer *>(rawBuf)->GetNativeHandle();
                        [nativeEnc setVertexBuffer:mtlBuf
                                            offset:static_cast<NSUInteger>(draw.vertexBuffers[i].offset)
                                           atIndex:METAL_VERTEX_BUFFER_SLOT_BASE + i];
                    }
                    if (encodeError)
                        break;
                    const MTLPrimitiveType topology =
                        ToMetalPrimitiveType(boundPipeline != nullptr ? boundPipeline->GetTopology() : PrimitiveTopology::TRIANGLE_LIST);
                    if (draw.indirectBuffer) {
                        id<MTLBuffer> indirectBuf = (__bridge id<MTLBuffer>)draw.indirectBuffer->GetNativeHandle();
                        if (draw.isIndexed) {
                            id<MTLBuffer>      ib              = (__bridge id<MTLBuffer>)draw.indexBuffer->GetNativeHandle();
                            const MTLIndexType mtlIndexType    = ToMetalIndexType(draw.indexType);
                            const uint32_t     effectiveStride =
                                draw.indirectStride != 0 ? draw.indirectStride
                                                         : static_cast<uint32_t>(sizeof(MTLDrawIndexedPrimitivesIndirectArguments));
                            SKY_ASSERT(effectiveStride >= sizeof(MTLDrawIndexedPrimitivesIndirectArguments));
                            for (uint32_t i = 0; i < draw.indirectDrawCount; ++i) {
                                [nativeEnc drawIndexedPrimitives:topology
                                                       indexType:mtlIndexType
                                                     indexBuffer:ib
                                               indexBufferOffset:static_cast<NSUInteger>(draw.indexOffset)
                                                  indirectBuffer:indirectBuf
                                            indirectBufferOffset:static_cast<NSUInteger>(draw.indirectOffset + uint64_t(i) * effectiveStride)];
                            }
                        } else {
                            const uint32_t effectiveStride =
                                draw.indirectStride != 0 ? draw.indirectStride
                                                         : static_cast<uint32_t>(sizeof(MTLDrawPrimitivesIndirectArguments));
                            SKY_ASSERT(effectiveStride >= sizeof(MTLDrawPrimitivesIndirectArguments));
                            for (uint32_t i = 0; i < draw.indirectDrawCount; ++i) {
                                [nativeEnc drawPrimitives:topology
                                           indirectBuffer:indirectBuf
                                     indirectBufferOffset:static_cast<NSUInteger>(draw.indirectOffset + uint64_t(i) * effectiveStride)];
                            }
                        }
                    } else if (draw.isIndexed) {
                        id<MTLBuffer>      ib           = (__bridge id<MTLBuffer>)draw.indexBuffer->GetNativeHandle();
                        const MTLIndexType mtlIndexType = ToMetalIndexType(draw.indexType);
                        const uint32_t     indexStride  = (mtlIndexType == MTLIndexTypeUInt32) ? 4u : 2u;
                        [nativeEnc drawIndexedPrimitives:topology
                                              indexCount:draw.indexed.indexCount
                                               indexType:mtlIndexType
                                             indexBuffer:ib
                                       indexBufferOffset:static_cast<NSUInteger>(draw.indexOffset + uint64_t(draw.indexed.firstIndex) * indexStride)
                                           instanceCount:draw.indexed.instanceCount
                                              baseVertex:draw.indexed.vertexOffset
                                            baseInstance:draw.indexed.firstInstance];
                    } else {
                        [nativeEnc drawPrimitives:topology
                                      vertexStart:draw.command.firstVertex
                                      vertexCount:draw.command.vertexCount
                                    instanceCount:draw.command.instanceCount
                                     baseInstance:draw.command.firstInstance];
                    }
                }
            } else if (const auto *compute = std::get_if<MetalComputeStep>(&step)) {
                id<MTLCommandBuffer>         cb        = (__bridge id<MTLCommandBuffer>)command->GetNativeHandle();
                id<MTLComputeCommandEncoder> nativeEnc = cb != nil ? [cb computeCommandEncoder] : nil;
                if (!nativeEnc) {
                    command->RecordError({GpuErrorCode::OUT_OF_MEMORY});
                    encodeError = FrameError{FrameErrorCode::ENCODE_FAILED, "Metal compute encoder creation failed", {GpuErrorCode::OUT_OF_MEMORY}};
                    break;
                }
                ComputeEncoderGuard encGuard(command, nativeEnc);
                command->NotifyEncoderBegin(MetalCommandBuffer::ActiveEncoderKind::Compute, (__bridge void *)nativeEnc);
                if (const auto err = command->GetRecordingError(); err.code != GpuErrorCode::NONE) {
                    encodeError = FrameError{FrameErrorCode::ENCODE_FAILED, "Metal compute encoder creation failed", err};
                    break;
                }
                if (bindlessEnabled) {
                    if (const auto *bindless = device.GetBindlessTable(); bindless && bindless->GetCapability() != BindlessCapability::NONE) {
                        if (void *resHandle = bindless->GetResourceTableBuffer(); resHandle != nullptr) {
                            [nativeEnc setBuffer:(__bridge id<MTLBuffer>)resHandle offset:0 atIndex:METAL_BINDLESS_FS_CS_RESOURCE_BUFFER_SLOT];
                        }
                        if (void *smpHandle = bindless->GetSamplerTableBuffer(); smpHandle != nullptr) {
                            [nativeEnc setBuffer:(__bridge id<MTLBuffer>)smpHandle offset:0 atIndex:METAL_BINDLESS_FS_CS_SAMPLER_BUFFER_SLOT];
                        }
                        bindless->EncodeResidency((__bridge void *)nativeEnc, false, {}, useResidencySet);
                    }
                }
                if (compute->pipeline == nullptr || compute->pipeline->GetDevice() != &device) {
                    encodeError = MakeError(FrameErrorCode::ENCODE_FAILED, "Invalid Metal compute pipeline or device mismatch");
                    break;
                }
                const auto *mtlPso = static_cast<const MetalComputePipeline *>(compute->pipeline.Get());
                [nativeEnc setComputePipelineState:(__bridge id<MTLComputePipelineState>)mtlPso->GetNativeHandle()];
                for (const auto &set : compute->sets) {
                    const auto &table = *set.table;
                    for (const auto &b : table.buffers) {
                        const NSUInteger offset = static_cast<NSUInteger>(
                            b.offset + (b.dynamicOffsetIndex != UINT32_MAX ? set.dynamicOffsets[b.dynamicOffsetIndex] : 0u));
                        [nativeEnc setBuffer:(__bridge id<MTLBuffer>)b.buffer->GetNativeHandle() offset:offset atIndex:b.slot];
                    }
                    for (const auto &t : table.textures)
                        [nativeEnc setTexture:(__bridge id<MTLTexture>)t.image->GetNativeHandle() atIndex:t.slot];
                    for (const auto &s : table.samplers)
                        [nativeEnc setSamplerState:(__bridge id<MTLSamplerState>)s.sampler->GetNativeHandle() atIndex:s.slot];
                }
                if (compute->pushConstantSize > 0 && compute->pushConstantSlot != UINT32_MAX) {
                    [nativeEnc setBytes:compute->pushConstants.data.data() length:compute->pushConstantSize atIndex:compute->pushConstantSlot];
                }
                uint32_t tg[3] = {1, 1, 1};
                mtlPso->GetThreadGroupSize(tg);
                const MTLSize threadsPerGroup = MTLSizeMake(tg[0], tg[1], tg[2]);
                if (compute->indirectBuffer) {
                    id<MTLBuffer> indirectBuf = (__bridge id<MTLBuffer>)compute->indirectBuffer->GetNativeHandle();
                    [nativeEnc dispatchThreadgroupsWithIndirectBuffer:indirectBuf
                                                 indirectBufferOffset:static_cast<NSUInteger>(compute->indirectOffset)
                                                threadsPerThreadgroup:threadsPerGroup];
                } else {
                    const MTLSize threadgroups = MTLSizeMake(compute->groupsX, compute->groupsY, compute->groupsZ);
                    [nativeEnc dispatchThreadgroups:threadgroups threadsPerThreadgroup:threadsPerGroup];
                }
            }
            command->ClearStepAliasFences();
            if (encodeError || command->GetRecordingError().code != GpuErrorCode::NONE)
                break;
        }
        command->ClearStepAliasFences();
        return encodeError;
    }
} // namespace sky::aurora
