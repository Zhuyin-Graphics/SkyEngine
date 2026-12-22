#include "GraphAnalysisInternal.h"

#include <aurora/rdg/FrameBindingLookup.h>

#include <algorithm>
#include <functional>
#include <tuple>

namespace sky::aurora {

    std::variant<FrameError, RasterBufferRange> ResolveFrameBufferRange(const FrameBufferBinding &binding, uint64_t bufferSize) noexcept
    {
        auto range = binding.range;
        if (binding.access >= FrameAccessMode::END || binding.kind >= FrameBufferBindingKind::END || !range.size || range.offset >= bufferSize ||
            binding.dynamicOffset > bufferSize - range.offset)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid declared buffer range/access"};
        range.offset += binding.dynamicOffset;
        if (range.size > bufferSize - range.offset)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Declared buffer range exceeds storage"};
        if (binding.kind == FrameBufferBindingKind::STORAGE) {
            const auto stride = binding.bufferKind == ShaderBufferKind::RAW ? 4u : binding.elementStride;
            if ((binding.resourceAccess != ShaderResourceAccess::READ_ONLY && binding.resourceAccess != ShaderResourceAccess::READ_WRITE) ||
                (binding.resourceAccess == ShaderResourceAccess::READ_ONLY && binding.access != FrameAccessMode::READ) ||
                (binding.bufferKind != ShaderBufferKind::RAW && binding.bufferKind != ShaderBufferKind::STRUCTURED) ||
                (binding.bufferKind == ShaderBufferKind::RAW && binding.elementStride) || !stride || stride % 4 || range.offset % stride ||
                range.size % stride)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid explicit storage buffer view or read-only access"};
        }
        return range;
    }

    std::variant<FrameError, RasterImageView>
    ResolveFrameImageView(const FrameImageBinding &binding, const Image::Descriptor &desc, bool storage) noexcept
    {
        if (binding.access >= FrameAccessMode::END || binding.kind >= FrameImageBindingKind::END ||
            (binding.view.type != ImageViewType::VIEW_2D && binding.view.type != ImageViewType::VIEW_2D_ARRAY))
            return rdg_detail::MakeCompileError("Invalid declared image view range/access");
        const auto resolved = rdg_detail::NormalizeImageView(binding.view, desc, "Invalid declared image view range/access");
        if (const auto *error = std::get_if<FrameError>(&resolved))
            return *error;
        const auto &view = std::get<RasterImageView>(resolved);
        if (storage && (view.mipCount != 1 || desc.samples != SampleCount::X1))
            return rdg_detail::MakeCompileError("Compute storage images require a single mip and sample");
        return view;
    }

    std::vector<uint32_t> ResolveComputeDynamicOffsets(const FrameComputePass &pass, uint32_t set)
    {
        const auto                                   bindings = ResolveComputeBindings(pass);
        const FrameBindingLookup<FrameBufferBinding> buffers(bindings.buffers);
        std::vector<std::pair<uint32_t, uint32_t>>   ordered;
        for (const auto &resource : pass.shader->GetReflection().resources) {
            if (resource.set != set ||
                (resource.type != ShaderResourceType::UNIFORM_BUFFER_DYNAMIC && resource.type != ShaderResourceType::STORAGE_BUFFER_DYNAMIC))
                continue;
            const auto *found = buffers.Find(set, resource.binding);
            if (found != nullptr)
                ordered.emplace_back(resource.binding, found->dynamicOffset);
        }
        std::sort(ordered.begin(), ordered.end());
        std::vector<uint32_t> offsets;
        offsets.reserve(ordered.size());
        for (const auto &[binding, offset] : ordered)
            offsets.push_back(offset);
        return offsets;
    }

    bool IsRasterResourceSupported(const ShaderResource &resource) noexcept
    {
        if (resource.count != 1 || resource.descriptorArray || resource.set >= MAX_SHADER_SETS || resource.binding >= 32)
            return false;
        switch (resource.type) {
        case ShaderResourceType::STORAGE_BUFFER:
            return resource.access == ShaderResourceAccess::READ_ONLY && resource.bufferKind == ShaderBufferKind::STRUCTURED &&
                   resource.elementStride && resource.elementStride <= 2048 && !(resource.elementStride % 4);
        case ShaderResourceType::UNIFORM_BUFFER:
        case ShaderResourceType::UNIFORM_BUFFER_DYNAMIC: return true;
        case ShaderResourceType::SAMPLER: return resource.sampler == ShaderSamplerType::REGULAR;
        case ShaderResourceType::SAMPLED_IMAGE:
            return resource.texture.dimension == ShaderTextureDimension::D2 && !resource.texture.multisampled &&
                   resource.texture.scalarType == ShaderScalarType::FLOAT &&
                   (resource.texture.components == 4 || resource.texture.components == 2 || resource.texture.components == 1);
        case ShaderResourceType::INPUT_ATTACHMENT:
            return resource.access == ShaderResourceAccess::READ_ONLY && resource.texture.dimension == ShaderTextureDimension::D2 &&
                   !resource.texture.arrayed && resource.texture.scalarType == ShaderScalarType::FLOAT &&
                   (resource.texture.components == 4 || resource.texture.components == 2 || resource.texture.components == 1) &&
                   resource.inputAttachmentIndex < MAX_COLOR_ATTACHMENTS && resource.stages == ShaderStageFlags(ShaderStageFlagBit::FS);
        default: return false;
        }
    }

    std::optional<FrameError> ValidatePushConstants(const FramePushConstants &pc,
                                                    const ShaderReflection   &reflection,
                                                    ShaderStageFlags          allowedStages) noexcept
    {
        if (pc.size > MAX_PUSH_CONSTANT_BYTES)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Push constant payload exceeds 128 bytes"};
        if ((pc.size % 4u) != 0u)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Push constant size must be 4-byte aligned"};
        if (pc.size > 0 && !pc.stages)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Non-empty push constants require shader stage flags"};
        if (pc.stages && (pc.stages.value & ~allowedStages.value) != 0u)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Push constant stages exceed allowed pass stages"};
        if (reflection.pushConstants.empty()) {
            if (pc.size > 0 || pc.stages)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader does not declare push constants"};
            return {};
        }

        uint32_t         requiredEnd = 0;
        ShaderStageFlags requiredStages;
        for (const auto &range : reflection.pushConstants) {
            if (!range.size || (range.offset % 4u) != 0u || (range.size % 4u) != 0u || range.offset > MAX_PUSH_CONSTANT_BYTES ||
                range.size > MAX_PUSH_CONSTANT_BYTES - range.offset)
                return FrameError{FrameErrorCode::UNSUPPORTED, "Reflected push constant range exceeds 128 bytes or 4-byte alignment"};
            requiredEnd = std::max(requiredEnd, range.offset + range.size);
            requiredStages |= range.stageFlags;
        }
        if (pc.size < requiredEnd || (pc.stages.value & requiredStages.value) != requiredStages.value)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Push constant payload does not cover reflected ranges or stages"};
        return {};
    }

    namespace rdg_detail {
        std::optional<FrameError> ValidatePassKinds(const FrameGraphData &data, const FramePassResourceUses &uses, bool allowOverlappingWrites)
        {
            const auto isWritable = [](const FrameBufferUse &use) {
                return use.access != FrameAccessMode::READ ||
                       (use.kind == FrameBufferUseKind::STORAGE && use.resourceAccess != ShaderResourceAccess::READ_ONLY);
            };
            for (size_t i = 0; i < uses.buffers.size(); ++i) {
                const auto &a      = uses.buffers[i];
                const bool  aWrite = isWritable(a);
                for (size_t j = 0; j < i; ++j) {
                    const auto &b = uses.buffers[j];
                    if (a.range.buffer.index != b.range.buffer.index)
                        continue;
                    const bool bWrite = isWritable(b);
                    if (!aWrite && !bWrite)
                        continue;
                    if (a.kind != b.kind)
                        return MakeCompileError("A pass cannot combine writable storage with another buffer state");
                    if (a.resourceAccess != b.resourceAccess)
                        return MakeCompileError("A pass cannot combine read-only and writable storage on one buffer");
                    if (!allowOverlappingWrites && a.range.offset < b.range.offset + b.range.size && b.range.offset < a.range.offset + a.range.size)
                        return MakeCompileError("A pass has conflicting overlapping writable storage buffer accesses");
                }
            }
            struct ImageCellUse {
                FrameImageUseKind kind     = FrameImageUseKind::END;
                bool              hasWrite = false;
            };
            std::vector<std::vector<ImageCellUse>> imageKinds(data.images.size());
            for (const auto &use : uses.images) {
                const auto &desc  = data.images[use.image.index].descriptor;
                const auto &range = use.range;
                auto       &cells = imageKinds[use.image.index];
                if (cells.empty())
                    cells.resize(uint64_t(desc.mipLevels) * desc.arrayLayers);
                const bool writes = use.access != FrameAccessMode::READ;
                for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer)
                    for (uint32_t mip = range.baseLevel; mip < range.baseLevel + range.levels; ++mip) {
                        auto &previous = cells[uint64_t(layer) * desc.mipLevels + mip];
                        if (previous.kind != FrameImageUseKind::END) {
                            if (previous.kind != use.kind)
                                return MakeCompileError("A pass cannot use overlapping image views as both sampled and storage");
                            if (!allowOverlappingWrites && (previous.hasWrite || writes))
                                return MakeCompileError("A pass has conflicting overlapping writable storage image accesses");
                        }
                        previous.kind     = use.kind;
                        previous.hasWrite = previous.hasWrite || writes;
                    }
            }
            return {};
        }

        std::optional<FrameError>
        ValidateComputeBindings(const FrameComputePass &pass, const ShaderReflection &reflection, const ComputeBindingDraft &bindings)
        {
            if (!pass.shader)
                return MakeCompileError("Compute pass requires a shader");
            if (const auto *indirect = std::get_if<ComputeIndirectDispatch>(&pass.dispatch)) {
                const auto &arguments = indirect->arguments;
                const auto  layout    = std::get<IndirectArgumentLayout>(ResolveIndirectArgumentLayout(IndirectCommandKind::DISPATCH));
                if (arguments.offset % 4 || arguments.size < layout.size)
                    return MakeCompileError("Invalid indirect dispatch argument range");
            } else {
                const auto &direct = std::get<CmdDispatch>(pass.dispatch);
                if (!direct.x || !direct.y || !direct.z)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Compute dispatch dimensions must be nonzero"};
            }
            if (auto error = ValidatePushConstants(pass.pushConstants, reflection, ShaderStageFlagBit::CS))
                return error;
            if (bindings.buffers.size() + bindings.images.size() + bindings.samplers.size() != reflection.resources.size())
                return MakeCompileError("Compute bindings do not match shader reflection");
            const FrameBindingLookup<FrameBufferBinding>   buffers(bindings.buffers);
            const FrameBindingLookup<FrameImageBinding>    images(bindings.images);
            const FrameBindingLookup<RasterSamplerBinding> samplers(bindings.samplers);
            for (size_t i = 0; i < reflection.resources.size(); ++i) {
                const auto &resource = reflection.resources[i];
                if (resource.count != 1 || resource.descriptorArray || resource.set >= MAX_SHADER_SETS || resource.binding >= 32)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported compute descriptor shape"};
                for (size_t j = 0; j < i; ++j)
                    if (reflection.resources[j].set == resource.set && reflection.resources[j].binding == resource.binding)
                        return MakeCompileError("Duplicate reflected compute binding");
                switch (resource.type) {
                case ShaderResourceType::SAMPLER: {
                    const auto *found = samplers.Find(resource.set, resource.binding);
                    if (!found || !found->sampler || resource.sampler != ShaderSamplerType::REGULAR)
                        return MakeCompileError("Missing compute sampler binding");
                    break;
                }
                case ShaderResourceType::SAMPLED_IMAGE: {
                    const auto *found = images.Find(resource.set, resource.binding);
                    if (!found || found->access != FrameAccessMode::READ ||
                        (found->kind != FrameImageBindingKind::REFLECTED && found->kind != FrameImageBindingKind::SAMPLED) ||
                        resource.texture.dimension != ShaderTextureDimension::D2 || resource.texture.multisampled ||
                        resource.texture.arrayed != (found->view.type == ImageViewType::VIEW_2D_ARRAY))
                        return MakeCompileError("Invalid compute sampled image binding");
                    break;
                }
                case ShaderResourceType::STORAGE_IMAGE: {
                    const auto *found = images.Find(resource.set, resource.binding);
                    if (!found ||
                        (resource.access != ShaderResourceAccess::READ_ONLY && resource.access != ShaderResourceAccess::READ_WRITE) ||
                        (resource.access == ShaderResourceAccess::READ_ONLY && found->access != FrameAccessMode::READ) ||
                        resource.texture.dimension != ShaderTextureDimension::D2 || resource.texture.multisampled ||
                        (found->kind != FrameImageBindingKind::REFLECTED && found->kind != FrameImageBindingKind::STORAGE) ||
                        resource.texture.arrayed != (found->view.type == ImageViewType::VIEW_2D_ARRAY))
                        return MakeCompileError("Invalid compute storage image binding");
                    break;
                }
                case ShaderResourceType::UNIFORM_BUFFER:
                case ShaderResourceType::UNIFORM_BUFFER_DYNAMIC: {
                    const auto *found = buffers.Find(resource.set, resource.binding);
                    if (!found || found->access != FrameAccessMode::READ ||
                        (found->kind != FrameBufferBindingKind::REFLECTED && found->kind != FrameBufferBindingKind::UNIFORM) ||
                        (resource.type == ShaderResourceType::UNIFORM_BUFFER && found->dynamicOffset))
                        return MakeCompileError("Invalid compute uniform buffer binding");
                    break;
                }
                case ShaderResourceType::STORAGE_BUFFER:
                case ShaderResourceType::STORAGE_BUFFER_DYNAMIC: {
                    const auto *found = buffers.Find(resource.set, resource.binding);
                    if (!found || (found->kind != FrameBufferBindingKind::REFLECTED && found->kind != FrameBufferBindingKind::STORAGE) ||
                        (resource.type == ShaderResourceType::STORAGE_BUFFER && found->dynamicOffset) ||
                        (resource.access == ShaderResourceAccess::READ_ONLY && found->access != FrameAccessMode::READ) ||
                        (resource.access != ShaderResourceAccess::READ_ONLY && resource.access != ShaderResourceAccess::READ_WRITE))
                        return MakeCompileError("Invalid compute storage buffer binding");
                    const auto stride = resource.bufferKind == ShaderBufferKind::RAW ? 4u : resource.elementStride;
                    if ((resource.bufferKind != ShaderBufferKind::RAW && resource.bufferKind != ShaderBufferKind::STRUCTURED) ||
                        (resource.bufferKind == ShaderBufferKind::RAW && resource.elementStride) || !stride || stride % 4 ||
                        found->range.offset % stride || found->dynamicOffset % stride || found->range.size % stride)
                        return MakeCompileError("Compute storage buffer range does not match the shader storage shape");
                    break;
                }
                default: return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported compute resource type"};
                }
            }
            for (const auto &block : reflection.blocks) {
                const auto *found = buffers.Find(block.set, block.binding);
                if (!found || found->access != FrameAccessMode::READ || !block.size || block.size > found->range.size)
                    return MakeCompileError("Compute uniform range does not cover reflected block");
            }
            return {};
        }

        std::optional<FrameError>
        ValidateRasterBindingsImpl(const RasterDraw &draw, const ShaderReflection &reflection, const RasterBindingDraft &bindings)
        {
            for (const auto &use : draw.groups) {
                for (const auto &binding : use.bufferUses)
                    if (binding.access != FrameAccessMode::READ)
                        return MakeCompileError("Raster buffer group use must be read-only");
                for (const auto &binding : use.imageUses)
                    if (binding.access != FrameAccessMode::READ)
                        return MakeCompileError("Raster image group use must be read-only");
                if (use.group) {
                    for (const auto &binding : use.group->GetData().buffers)
                        if (binding.kind != FrameBufferBindingKind::UNIFORM && binding.kind != FrameBufferBindingKind::STORAGE)
                            return MakeCompileError("Raster buffer group requires an explicit descriptor kind");
                    for (const auto &binding : use.group->GetData().images)
                        if (binding.kind != FrameImageBindingKind::SAMPLED && binding.kind != FrameImageBindingKind::INPUT_ATTACHMENT)
                            return MakeCompileError("Raster image group requires a sampled or input-attachment descriptor");
                }
            }
            if (auto error = ValidatePushConstants(draw.pushConstants, reflection, ShaderStageFlagBit::VS | ShaderStageFlagBit::FS))
                return error;
            if (reflection.resources.size() !=
                bindings.uniforms.size() + bindings.storage.size() + bindings.images.size() + bindings.inputAttachments.size() +
                    bindings.samplers.size())
                return MakeCompileError("Raster bindings do not match shader reflection");
            const FrameBindingLookup<RasterUniformBinding> uniforms(bindings.uniforms);
            const FrameBindingLookup<RasterUniformBinding> storage(bindings.storage);
            const FrameBindingLookup<RasterImageBinding>   images(bindings.images);
            const FrameBindingLookup<RasterImageBinding>   inputAttachments(bindings.inputAttachments);
            const FrameBindingLookup<RasterSamplerBinding> samplers(bindings.samplers);
            for (size_t i = 0; i < reflection.resources.size(); ++i) {
                const auto &resource = reflection.resources[i];
                if (!IsRasterResourceSupported(resource))
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported raster descriptor shape/type/count/set"};
                for (size_t j = 0; j < i; ++j)
                    if (reflection.resources[j].set == resource.set && reflection.resources[j].binding == resource.binding)
                        return MakeCompileError("Duplicate reflected binding");
                if (resource.type == ShaderResourceType::SAMPLED_IMAGE) {
                    const auto *binding = images.Find(resource.set, resource.binding);
                    if (!binding || resource.texture.arrayed != (binding->view.type == ImageViewType::VIEW_2D_ARRAY))
                        return MakeCompileError("Missing sampled image binding or shader/view dimension mismatch");
                    continue;
                }
                if (resource.type == ShaderResourceType::INPUT_ATTACHMENT) {
                    const auto *binding = inputAttachments.Find(resource.set, resource.binding);
                    if (!binding || binding->view.type != ImageViewType::VIEW_2D || (binding->view.mipCount && binding->view.mipCount != 1) ||
                        binding->view.layerCount != 1)
                        return MakeCompileError("Missing or invalid input attachment binding");
                    continue;
                }
                if (resource.type == ShaderResourceType::SAMPLER) {
                    if (!samplers.Find(resource.set, resource.binding))
                        return MakeCompileError("Missing sampler binding");
                    continue;
                }
                const auto *found = uniforms.Find(resource.set, resource.binding);
                if (resource.type == ShaderResourceType::STORAGE_BUFFER) {
                    const auto *buffer = storage.Find(resource.set, resource.binding);
                    if (!buffer || buffer->dynamicOffset || !buffer->range.size || buffer->range.size % resource.elementStride ||
                        buffer->range.offset % resource.elementStride) {
                        return MakeCompileError("Missing storage binding or incompatible element range");
                    }
                    continue;
                }
                if (!found || (resource.type == ShaderResourceType::UNIFORM_BUFFER && found->dynamicOffset))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                      "Missing uniform binding or unexpected dynamic offset set=" + std::to_string(resource.set) + " binding=" +
                                          std::to_string(resource.binding) + " type=" + std::to_string(static_cast<uint32_t>(resource.type))};
            }
            for (const auto &block : reflection.blocks) {
                const auto *found = uniforms.Find(block.set, block.binding);
                if (!found || !block.size || block.size > found->range.size)
                    return MakeCompileError("Uniform range does not cover reflected block");
            }
            return {};
        }
    } // namespace rdg_detail

    std::optional<FrameError> ValidateRasterBindings(const RasterDraw &draw, const ShaderReflection &reflection) noexcept
    {
        if (const auto error = ValidateBindingGroups(draw.shader.Get(), draw.groups))
            return *error;
        const auto bindings = ResolveRasterBindings(draw);
        return rdg_detail::ValidateRasterBindingsImpl(draw, reflection, bindings);
    }

    bool RasterPipelineLess(const RasterDraw &a, const RasterDraw &b) noexcept
    {
        auto blend = [](const BlendState &s) {
            return std::tuple{s.blendEn, s.writeMask, s.srcColor, s.dstColor, s.srcAlpha, s.dstAlpha, s.colorBlendOp, s.alphaBlendOp};
        };
        if (a.shader.Get() != b.shader.Get())
            return std::less<const Shader *>{}(a.shader.Get(), b.shader.Get());
        if (blend(a.blend) != blend(b.blend))
            return blend(a.blend) < blend(b.blend);
        if (a.blendStates.size() != b.blendStates.size())
            return a.blendStates.size() < b.blendStates.size();
        for (size_t i = 0; i < a.blendStates.size(); ++i)
            if (blend(a.blendStates[i]) != blend(b.blendStates[i]))
                return blend(a.blendStates[i]) < blend(b.blendStates[i]);
        if (a.depth != b.depth)
            return std::tie(a.depth.test, a.depth.write, a.depth.compare) < std::tie(b.depth.test, b.depth.write, b.depth.compare);
        if (a.cullMode.value != b.cullMode.value)
            return a.cullMode.value < b.cullMode.value;
        if (a.attributes != b.attributes)
            return std::lexicographical_compare(a.attributes.begin(), a.attributes.end(), b.attributes.begin(), b.attributes.end(),
                                                [](const auto &x, const auto &y) {
                                                    return std::tie(x.location, x.binding, x.offset, x.format, x.semantic, x.semanticIndex) <
                                                           std::tie(y.location, y.binding, y.offset, y.format, y.semantic, y.semanticIndex);
                                                });
        if (a.vertices.size() != b.vertices.size())
            return a.vertices.size() < b.vertices.size();
        for (size_t i = 0; i < a.vertices.size(); ++i)
            if (a.vertices[i].stride != b.vertices[i].stride || a.vertices[i].rate != b.vertices[i].rate)
                return std::tie(a.vertices[i].stride, a.vertices[i].rate) < std::tie(b.vertices[i].stride, b.vertices[i].rate);
        return false;
    }

    PipelineState RasterPipelineState(const RasterDraw &draw, uint32_t colorAttachmentCount)
    {
        PipelineState  result;
        const uint32_t count = std::min<uint32_t>(colorAttachmentCount, MAX_COLOR_ATTACHMENTS);
        result.blendStates.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
            result.blendStates.push_back(ResolveDrawBlendState(draw, i));
        result.rasterState.depthClipEnable = true;
        result.rasterState.cullMode        = draw.cullMode;
        result.depthStencil.depthTest      = draw.depth.test;
        result.depthStencil.depthWrite     = draw.depth.write;
        result.depthStencil.compareOp      = draw.depth.compare;
        for (uint32_t i = 0; i < draw.vertices.size(); ++i)
            result.vertexBindings.push_back({i, draw.vertices[i].stride, draw.vertices[i].rate});
        for (const auto &attr : draw.attributes)
            result.vertexAttributes.push_back({attr.location, attr.binding, attr.offset, attr.format, attr.semantic.c_str(), attr.semanticIndex});
        return result;
    }

} // namespace sky::aurora
