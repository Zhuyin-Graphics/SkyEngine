#include "GraphAnalysisInternal.h"

#include <aurora/rdg/FrameBindingLookup.h>
#include <aurora/rdg/GraphIntervalSet.h>
#include <core/environment/Singleton.h>
#include <core/memory/Memory.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace sky::aurora {
    namespace {
        using Range = ImageContentSpan;

        struct Use {
            uint32_t resource;
            Range    range;
        };

        struct Accesses {
            std::vector<Use>      reads, writes, defines;
            bool                  sideEffect              = false;
            bool                  preservesPreviousWrites = false;
            FramePassResourceUses resources;
        };

        void NormalizeUses(std::vector<Use> &uses)
        {
            std::sort(uses.begin(), uses.end(), [](const auto &a, const auto &b) {
                return std::tie(a.resource, a.range.begin, a.range.end) < std::tie(b.resource, b.range.begin, b.range.end);
            });
            size_t merged = 0;
            for (const auto use : uses) {
                if (merged && uses[merged - 1].resource == use.resource && uses[merged - 1].range.end >= use.range.begin)
                    uses[merged - 1].range.end = std::max(uses[merged - 1].range.end, use.range.end);
                else
                    uses[merged++] = use;
            }
            uses.resize(merged);
        }

        FrameError WithPass(FrameError error, uint32_t pass)
        {
            error.message = "pass=" + std::to_string(pass) + ": " + error.message;
            return error;
        }

        FrameError WithBuffer(FrameError error, GraphBufferHandle buffer, uint64_t offset, uint64_t size)
        {
            error.message += " buffer=" + std::to_string(buffer.index) + " graph=" + std::to_string(buffer.graph) +
                             " offset=" + std::to_string(offset) + " size=" + std::to_string(size);
            return error;
        }

        FrameError WithImage(FrameError error, GraphImageHandle image, const RasterImageView &view = {})
        {
            error.message += " image=" + std::to_string(image.index) + " graph=" + std::to_string(image.graph) +
                             " mip=" + std::to_string(view.baseMip) + " mipCount=" + std::to_string(view.mipCount) +
                             " layer=" + std::to_string(view.baseLayer) + " layerCount=" + std::to_string(view.layerCount);
            return error;
        }

        bool DoesFullCoverageDefineColor(const FrameRasterPass &raster, uint32_t colorIndex, Extent2D extent, PixelFormat format) noexcept
        {
            if (!raster.fullCoverage || raster.draws.empty())
                return false;
            const uint32_t components = std::min<uint32_t>(GetImageFormatInfo(format).components, 4u);
            if (components == 0u)
                return false;
            const uint8_t requiredMask = static_cast<uint8_t>((1u << components) - 1u);
            for (const auto &draw : raster.draws) {
                if (draw.indirect.has_value())
                    continue;
                const bool hasTriangle = draw.indexed ? (draw.indexed->command.indexCount >= 3u && draw.indexed->command.instanceCount >= 1u)
                                                      : (draw.command.vertexCount >= 3u && draw.command.instanceCount >= 1u);
                if (!hasTriangle)
                    continue;
                const auto &scissor     = draw.scissor;
                const bool  fullScissor = scissor.offset.x == 0 && scissor.offset.y == 0 &&
                                         ((scissor.extent.width == 0u && scissor.extent.height == 0u) ||
                                          (scissor.extent.width == extent.width && scissor.extent.height == extent.height));
                if (!fullScissor)
                    continue;
                const auto &blend = ResolveDrawBlendState(draw, colorIndex);
                if (blend.blendEn || (blend.writeMask & requiredMask) != requiredMask)
                    continue;
                if (draw.depth.test)
                    continue;
                return true;
            }
            return false;
        }

        class FrameGraphAnalyzer {
        public:
            explicit FrameGraphAnalyzer(const FrozenFrameGraph &graph)
                : graph(graph), data(graph.GetData()), imageBase(static_cast<uint32_t>(data.buffers.size()))
            {
            }

            FrameGraphAnalysisResult Analyze()
            {
                if (auto error = ValidateResources())
                    return *error;
                if (auto error = CollectPassAccesses())
                    return *error;
                if (auto error = CollectExports())
                    return *error;
                return ValidateContents(CullPasses());
            }

        private:
            bool ChargeDeclarations(uint64_t count)
            {
                if (count > declarationsRemaining)
                    return false;
                declarationsRemaining -= count;
                return true;
            }

            bool CountGroups(const FrameBindingGroups &groups)
            {
                for (const auto &use : groups) {
                    if (!ChargeDeclarations(use.bufferUses.size()) || !ChargeDeclarations(use.imageUses.size()))
                        return false;
                    if (use.group) {
                        const auto &group = use.group->GetData();
                        if (!ChargeDeclarations(group.buffers.size()) || !ChargeDeclarations(group.images.size()) ||
                            !ChargeDeclarations(group.samplers.size()))
                            return false;
                    }
                }
                return true;
            }

            bool CountDeclarations(const BufferCopyPass &)
            {
                return ChargeDeclarations(2);
            }

            bool CountDeclarations(const BufferImageCopyPass &)
            {
                return ChargeDeclarations(2);
            }

            bool CountDeclarations(const FrameComputePass &pass)
            {
                return CountGroups(pass.groups) && ChargeDeclarations(std::holds_alternative<ComputeIndirectDispatch>(pass.dispatch) ? 1 : 0);
            }

            bool CountDeclarations(const ClearImagePass &)
            {
                return ChargeDeclarations(1);
            }

            bool CountDeclarations(const FrameRasterPass &pass)
            {
                uint64_t attachments = (pass.depth ? 1 : 0) + (pass.depth && pass.depth->resolve ? 1 : 0) + pass.inputAttachments.size();
                if (!pass.colors.empty()) {
                    attachments += pass.colors.size();
                    for (const auto &att : pass.colors)
                        if (att.resolve)
                            ++attachments;
                } else {
                    attachments += (pass.color != GraphImageHandle{} ? 1 : 0) + (pass.colorResolve ? 1 : 0);
                }
                if (!ChargeDeclarations(attachments) || !ChargeDeclarations(pass.draws.size()))
                    return false;
                for (const auto &draw : pass.draws)
                    if (!ChargeDeclarations(draw.vertices.size()) || !ChargeDeclarations(draw.attributes.size()) ||
                        !ChargeDeclarations(draw.blendStates.size()) || !ChargeDeclarations((draw.indexed ? 1 : 0) + (draw.indirect ? 1 : 0)) ||
                        !CountGroups(draw.groups))
                        return false;
                return true;
            }

            std::optional<FrameError> ChargeAccessWork(uint64_t count)
            {
                if (count > accessWorkRemaining)
                    return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Frame access work budget exceeded"};
                accessWorkRemaining -= count;
                return {};
            }

            bool ValidBuffer(GraphBufferHandle handle, uint64_t offset, uint64_t size) const
            {
                return handle.graph == graph.GetId() && handle.index < data.buffers.size() && size && offset < data.buffers[handle.index].size &&
                       size <= data.buffers[handle.index].size - offset;
            }

            bool ValidImage(GraphImageHandle handle) const
            {
                return handle.graph == graph.GetId() && handle.index < data.images.size();
            }

            std::optional<FrameError> ValidateResources()
            {
                if (!graph.GetId() || data.buffers.size() > MAX_GRAPH_BUFFERS || data.images.size() > MAX_GRAPH_IMAGES ||
                    data.passes.size() > MAX_GRAPH_PASSES || data.exports.size() > MAX_GRAPH_EXPORTS || data.imageExports.size() > MAX_GRAPH_EXPORTS)
                    return rdg_detail::MakeCompileError("Invalid graph identity or graph budget exceeded");
                initialBuffers.resize(data.buffers.size());
                for (size_t i = 0; i < data.buffers.size(); ++i) {
                    const auto &buffer = data.buffers[i];
                    if (buffer.buffer.IsValid() == buffer.transient.has_value() || !buffer.size || !IsValidFrameBufferState(buffer.initial) ||
                        !IsValidFrameBufferState(buffer.final))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid buffer import"), {graph.GetId(), static_cast<uint32_t>(i)}, 0,
                                          buffer.size);
                    if (!buffer.initializedRanges.empty()) {
                        const auto contents = ResolveInitializedBufferContents(buffer);
                        if (const auto *error = std::get_if<FrameError>(&contents))
                            return WithBuffer(*error, {graph.GetId(), static_cast<uint32_t>(i)}, 0, buffer.size);
                        for (const auto &range : std::get<std::vector<BufferContentRange>>(contents))
                            initialBuffers[i].push_back({range.offset, range.offset + range.size});
                    }
                    if (buffer.transient) {
                        if (buffer.initialized || buffer.initial != CopyBufferState::COMMON || buffer.final != CopyBufferState::COMMON ||
                            buffer.size != buffer.transient->size || !buffer.transient->usage)
                            return WithBuffer(rdg_detail::MakeCompileError("Invalid transient buffer declaration"),
                                              {graph.GetId(), static_cast<uint32_t>(i)}, 0, buffer.size);
                        if (buffer.transient->memory != MemoryType::GPU_ONLY)
                            return WithBuffer({FrameErrorCode::UNSUPPORTED}, {graph.GetId(), static_cast<uint32_t>(i)}, 0, buffer.size);
                    }
                    for (size_t j = 0; j < i; ++j)
                        if (buffer.buffer.IsValid() && data.buffers[j].buffer == buffer.buffer)
                            return WithBuffer(rdg_detail::MakeCompileError("Duplicate physical buffer import"),
                                              {graph.GetId(), static_cast<uint32_t>(i)}, 0, buffer.size);
                }
                initialContents.resize(data.images.size());
                uint32_t initialRangeBudget = MAX_FRAME_IMAGE_INITIAL_RANGES;
                imageOffsets.resize(data.images.size());
                uint64_t imageSubresources = 0;
                for (size_t i = 0; i < data.images.size(); ++i) {
                    const auto &image      = data.images[i];
                    const auto &desc       = image.descriptor;
                    const bool  hasSurface = image.surface.IsValid() || image.surfaceAcquireSerial != 0;
                    if (image.image.IsValid() == image.transient || !desc.extent.width || !desc.extent.height ||
                        uint64_t(desc.extent.width) * desc.extent.height > UINT64_MAX / 4 || !desc.mipLevels || !desc.arrayLayers ||
                        desc.mipLevels > std::bit_width(std::max(desc.extent.width, desc.extent.height)) ||
                        uint64_t(desc.mipLevels) * desc.arrayLayers > UINT32_MAX || (image.initial == ImageLayout::UNDEFINED && image.initialized))
                        return WithImage(rdg_detail::MakeCompileError("Invalid image import"), {graph.GetId(), static_cast<uint32_t>(i)});
                    if (hasSurface && (!image.surface.IsValid() || image.surfaceAcquireSerial == 0 || !image.image.IsValid() || image.transient ||
                                       image.initialized || desc.samples != SampleCount::X1 || desc.mipLevels != 1 || desc.arrayLayers != 1 ||
                                       image.initial != ImageLayout::UNDEFINED || image.final != ImageLayout::PRESENT))
                        return WithImage(rdg_detail::MakeCompileError("Presentation images require an acquired surface image"),
                                         {graph.GetId(), static_cast<uint32_t>(i)});
                    if (!hasSurface)
                        for (const auto *boundary : {&image.initial, &image.final}) {
                            const auto *uniform = std::get_if<ImageLayout>(&boundary->layouts);
                            if (uniform ? *uniform == ImageLayout::PRESENT
                                        : std::ranges::find(std::get<std::vector<ImageLayout>>(boundary->layouts), ImageLayout::PRESENT) !=
                                              std::get<std::vector<ImageLayout>>(boundary->layouts).end())
                                return WithImage(FrameError{FrameErrorCode::UNSUPPORTED, "PRESENT requires an acquired surface image"},
                                                 {graph.GetId(), static_cast<uint32_t>(i)});
                        }
                    imageSubresources += uint64_t(desc.mipLevels) * desc.arrayLayers;
                    if (imageSubresources > MAX_FRAME_IMAGE_SUBRESOURCES)
                        return WithImage(rdg_detail::MakeCompileError("Frame image subresource budget exceeded"),
                                         {graph.GetId(), static_cast<uint32_t>(i)});
                    auto contents = ResolveInitializedImageContents(image, initialRangeBudget);
                    if (const auto *error = std::get_if<FrameError>(&contents))
                        return WithImage(*error, {graph.GetId(), static_cast<uint32_t>(i)});
                    auto &resolved = std::get<ResolvedImageContents>(contents);
                    initialRangeBudget -= resolved.expandedRanges;
                    initialContents[i] = std::move(resolved.ranges);
                    imageOffsets[i]    = std::move(resolved.subresourceOffsets);
                    if (image.transient) {
                        if (image.initialized || image.initial != ImageLayout::UNDEFINED || image.final != ImageLayout::GENERAL || !desc.usage)
                            return WithImage(rdg_detail::MakeCompileError("Invalid transient image declaration"),
                                             {graph.GetId(), static_cast<uint32_t>(i)});
                        if (desc.memory != MemoryType::GPU_ONLY || desc.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
                            return WithImage(FrameError{FrameErrorCode::UNSUPPORTED}, {graph.GetId(), static_cast<uint32_t>(i)});
                    }
                    if (desc.arrayLayers > UINT16_MAX)
                        return WithImage(FrameError{FrameErrorCode::UNSUPPORTED}, {graph.GetId(), static_cast<uint32_t>(i)});
                    if (desc.viewUsage.TestBit(ImageViewUsageFlagBit::CUBE_MAP_COMPATIBLE) &&
                        (desc.extent.width != desc.extent.height || desc.arrayLayers < 6 || desc.arrayLayers % 6))
                        return WithImage(rdg_detail::MakeCompileError("Invalid cube image declaration"), {graph.GetId(), static_cast<uint32_t>(i)});
                    if ((desc.format == PixelFormat::D32 &&
                         (desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET) || desc.usage.TestBit(ImageUsageFlagBit::STORAGE))) ||
                        (rdg_detail::IsColorAttachmentFormat(desc.format) && desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL)) ||
                        (rdg_detail::IsCompressedSampledFormat(desc.format) &&
                         (desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET) || desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL) ||
                          desc.usage.TestBit(ImageUsageFlagBit::STORAGE) || desc.samples != SampleCount::X1)))
                        return WithImage(rdg_detail::MakeCompileError("Image format/usage mismatch"), {graph.GetId(), static_cast<uint32_t>(i)});
                    if (desc.imageType != ImageType::IMAGE_2D ||
                        (hasSurface ? !rdg_detail::IsColorAttachmentFormat(desc.format)
                                    : (!rdg_detail::IsColorAttachmentFormat(desc.format) && !rdg_detail::IsCompressedSampledFormat(desc.format) &&
                                       desc.format != PixelFormat::D32)) ||
                        desc.extent.depth != 1)
                        return WithImage(FrameError{FrameErrorCode::UNSUPPORTED,
                                                    "Only RGBA8/BGRA8/RGBA16_FLOAT/RGBA32_FLOAT/R32_FLOAT/BC5/BC7/ASTC/D32 2D images are supported"},
                                         {graph.GetId(), static_cast<uint32_t>(i)});
                    if (desc.samples != SampleCount::X1 &&
                        ((desc.samples != SampleCount::X2 && desc.samples != SampleCount::X4 && desc.samples != SampleCount::X8) ||
                         (desc.format == PixelFormat::RGBA32_SFLOAT || desc.format == PixelFormat::RG32_SFLOAT ||
                          desc.format == PixelFormat::R32_SFLOAT) ||
                         desc.mipLevels != 1 || desc.memory != MemoryType::GPU_ONLY || desc.viewUsage ||
                         desc.usage !=
                             ImageUsageFlags(desc.format == PixelFormat::D32 ? ImageUsageFlagBit::DEPTH_STENCIL : ImageUsageFlagBit::RENDER_TARGET)))
                        return WithImage(FrameError{FrameErrorCode::UNSUPPORTED,
                                                    "MSAA requires 2/4/8-sample RGBA8/RGBA16_FLOAT color or D32 depth storage with one mip"},
                                         {graph.GetId(), static_cast<uint32_t>(i)});
                    for (size_t j = 0; j < i; ++j)
                        if (image.image.IsValid() && data.images[j].image == image.image)
                            return WithImage(rdg_detail::MakeCompileError("Duplicate physical image import"),
                                             {graph.GetId(), static_cast<uint32_t>(i)});
                }

                return {};
            }

            std::optional<FrameError> AddDeclaredBuffer(Accesses                 &out,
                                                        const FrameBufferBinding &binding,
                                                        bool                      descriptor,
                                                        FrameBufferBindingKind    kind,
                                                        const ShaderResource     *resource = nullptr)
            {
                if ((descriptor && (binding.set >= MAX_SHADER_SETS || binding.binding >= 32)) || binding.range.buffer.graph != graph.GetId() ||
                    binding.range.buffer.index >= data.buffers.size())
                    return WithBuffer(rdg_detail::MakeCompileError("Invalid declared buffer binding"), binding.range.buffer, binding.range.offset,
                                      binding.range.size);
                const auto &input    = data.buffers[binding.range.buffer.index];
                const auto  resolved = ResolveFrameBufferRange(binding, input.size);
                if (const auto *error = std::get_if<FrameError>(&resolved))
                    return WithBuffer(*error, binding.range.buffer, binding.range.offset, binding.range.size);
                const auto &range = std::get<RasterBufferRange>(resolved);
                const bool  read  = binding.access != FrameAccessMode::WRITE;
                const bool  write = binding.access != FrameAccessMode::READ;
                const auto  usage = input.transient ? input.transient->usage : input.usage;
                if (usage && !usage.TestBit(kind == FrameBufferBindingKind::UNIFORM ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE))
                    return WithBuffer(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Declared buffer kind does not match usage"}, binding.range.buffer,
                                      binding.range.offset, binding.range.size);
                if (const auto error = ChargeAccessWork(1))
                    return WithBuffer(*error, range.buffer, range.offset, range.size);
                out.resources.buffers.push_back(
                    {range, kind == FrameBufferBindingKind::UNIFORM ? FrameBufferUseKind::UNIFORM : FrameBufferUseKind::STORAGE, binding.access,
                     resource ? resource->stages : ShaderStageFlags{}, resource ? resource->access : binding.resourceAccess,
                     resource ? resource->bufferKind : binding.bufferKind, resource ? resource->elementStride : binding.elementStride});
                const Use use{range.buffer.index, {range.offset, range.offset + range.size}};
                if (read)
                    out.reads.push_back(use);
                if (write) {
                    out.writes.push_back(use);
                    out.defines.push_back(use);
                }
                return {};
            }

            std::optional<FrameError>
            AddDeclaredImage(Accesses &out, const FrameImageBinding &binding, bool descriptor, bool storage, ShaderStageFlags stages = {})
            {
                if ((descriptor && (binding.set >= MAX_SHADER_SETS || binding.binding >= 32)) || !ValidImage(binding.image))
                    return WithImage(rdg_detail::MakeCompileError("Invalid declared image binding"), binding.image, binding.view);
                const auto &input    = data.images[binding.image.index];
                const auto &desc     = input.descriptor;
                const auto  resolved = ResolveFrameImageView(binding, desc, storage && descriptor);
                if (const auto *error = std::get_if<FrameError>(&resolved))
                    return WithImage(*error, binding.image, binding.view);
                const auto &view  = std::get<RasterImageView>(resolved);
                const bool  read  = binding.access != FrameAccessMode::WRITE;
                const bool  write = binding.access != FrameAccessMode::READ;
                if (read && !storage && !desc.usage.TestBit(ImageUsageFlagBit::SAMPLED))
                    return WithImage(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Declared image read lacks sampled usage"}, binding.image,
                                     binding.view);
                if ((write || storage) && !desc.usage.TestBit(ImageUsageFlagBit::STORAGE))
                    return WithImage(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Declared image write lacks storage usage"}, binding.image,
                                     binding.view);
                if (const auto error = ChargeAccessWork(uint64_t(view.layerCount) * view.mipCount))
                    return WithImage(*error, binding.image, view);
                out.resources.images.push_back({binding.image,
                                                {view.baseMip, view.mipCount, view.baseLayer, view.layerCount},
                                                storage ? FrameImageUseKind::STORAGE : FrameImageUseKind::SAMPLED,
                                                binding.access,
                                                stages});
                for (uint32_t layer = view.baseLayer; layer < view.baseLayer + view.layerCount; ++layer) {
                    const auto  first   = uint64_t(layer) * desc.mipLevels + view.baseMip;
                    const auto &offsets = imageOffsets[binding.image.index];
                    const Use   use{static_cast<uint32_t>(imageBase) + binding.image.index, {offsets[first], offsets[first + view.mipCount]}};
                    if (read)
                        out.reads.push_back(use);
                    if (write) {
                        out.writes.push_back(use);
                        out.defines.push_back(use);
                    }
                }
                return {};
            }

            struct CachedRasterShader {
                FrameBindingLookup<ShaderResource>                    lookup{{}};
                std::array<uint32_t, MAX_SHADER_SETS>                 expectedMask{};
                std::array<uint32_t, MAX_SHADER_SETS>                 blockMask{};
                std::array<std::array<uint64_t, 32>, MAX_SHADER_SETS> blockMinSizes{};
                std::optional<FrameError>                             error;
            };

            const CachedRasterShader &GetCachedRasterShader(ShaderHandle shader, const ShaderReflection &reflection)
            {
                const auto [it, inserted] = rasterShaderCache.try_emplace(shader);
                if (!inserted)
                    return it->second;
                auto &info  = it->second;
                info.lookup = FrameBindingLookup<ShaderResource>(reflection.resources);
                for (const auto &range : reflection.pushConstants) {
                    if (!range.size || (range.offset % 4u) != 0u || (range.size % 4u) != 0u || range.offset > MAX_PUSH_CONSTANT_BYTES ||
                        range.size > MAX_PUSH_CONSTANT_BYTES - range.offset) {
                        info.error = FrameError{FrameErrorCode::UNSUPPORTED, "Reflected push constant range exceeds 128 bytes or 4-byte alignment"};
                        return info;
                    }
                }
                for (const auto &resource : reflection.resources) {
                    if (!IsRasterResourceSupported(resource)) {
                        info.error = FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported raster descriptor shape/type/count/set"};
                        return info;
                    }
                    const uint32_t bit = 1u << resource.binding;
                    if ((info.expectedMask[resource.set] & bit) != 0u) {
                        info.error = rdg_detail::MakeCompileError("Duplicate reflected binding");
                        return info;
                    }
                    info.expectedMask[resource.set] |= bit;
                }
                for (const auto &block : reflection.blocks) {
                    if (!block.size || block.set >= MAX_SHADER_SETS || block.binding >= 32) {
                        info.error = rdg_detail::MakeCompileError("Uniform range does not cover reflected block");
                        return info;
                    }
                    info.blockMask[block.set] |= (1u << block.binding);
                    info.blockMinSizes[block.set][block.binding] = std::max<uint64_t>(info.blockMinSizes[block.set][block.binding], block.size);
                }
                return info;
            }

            std::optional<FrameError> ValidateRasterGroupsCached(ShaderHandle shader, const FrameBindingGroups &groups)
            {
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    const auto &use = groups[set];
                    if (!use.group) {
                        if (!use.bufferUses.empty() || !use.imageUses.empty())
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Binding overrides require a group snapshot"};
                        continue;
                    }
                    const auto &groupData = use.group->GetData();
                    if (!shader.IsValid() || groupData.layoutOwner != shader || groupData.set != set)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Binding group layout owner or set does not match its use"};
                    if (!validatedRasterGroups.contains(use.group.get())) {
                        uint32_t occupiedMask = 0;
                        auto     occupy       = [&](uint32_t b) {
                            if (b >= 32 || (occupiedMask & (1u << b)) != 0u)
                                return false;
                            occupiedMask |= (1u << b);
                            return true;
                        };
                        for (const auto &binding : groupData.buffers)
                            if (!occupy(binding.binding) || binding.kind >= FrameBufferBindingKind::END)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate buffer group binding"};
                        for (const auto &binding : groupData.images)
                            if (!occupy(binding.binding) || binding.kind >= FrameImageBindingKind::END)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate image group binding"};
                        for (const auto &binding : groupData.samplers)
                            if (!occupy(binding.binding))
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate sampler group binding"};
                        validatedRasterGroups.insert(use.group.get());
                    }
                    if (!use.bufferUses.empty()) {
                        uint32_t overMask = 0;
                        for (const auto &overrideUse : use.bufferUses) {
                            const bool hasBuf =
                                std::ranges::any_of(groupData.buffers, [&](const auto &b) { return b.binding == overrideUse.binding; });
                            if (overrideUse.binding >= 32 || (overMask & (1u << overrideUse.binding)) != 0u ||
                                overrideUse.access >= FrameAccessMode::END || !hasBuf)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate buffer group use"};
                            overMask |= (1u << overrideUse.binding);
                        }
                    }
                    if (!use.imageUses.empty()) {
                        uint32_t overMask = 0;
                        for (const auto &overrideUse : use.imageUses) {
                            const bool hasImg =
                                std::ranges::any_of(groupData.images, [&](const auto &im) { return im.binding == overrideUse.binding; });
                            if (overrideUse.binding >= 32 || (overMask & (1u << overrideUse.binding)) != 0u ||
                                overrideUse.access >= FrameAccessMode::END || !hasImg)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate image group use"};
                            overMask |= (1u << overrideUse.binding);
                        }
                    }
                }
                return {};
            }

            std::optional<FrameError>
            CollectDraw(const RasterDraw &draw, const FrameRasterPass &raster, const ResolvedRasterColors &colors, Extent2D extent, Accesses &access)
            {
                if (const auto error = ValidateRasterGroupsCached(draw.shader, draw.groups))
                    return *error;

                size_t bufferCount       = 0;
                size_t sampledImageCount = 0;
                size_t inputAttCount     = 0;
                size_t samplerCount      = 0;
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    const auto &use = draw.groups[set];
                    if (!use.group)
                        continue;
                    const auto &g = use.group->GetData();
                    bufferCount += g.buffers.size();
                    for (const auto &img : g.images) {
                        if (img.kind == FrameImageBindingKind::INPUT_ATTACHMENT)
                            ++inputAttCount;
                        else
                            ++sampledImageCount;
                    }
                    samplerCount += g.samplers.size();
                }

                if (const auto error = ChargeAccessWork(draw.vertices.size() + bufferCount + (draw.indexed ? 1 : 0) + (draw.indirect ? 1 : 0)))
                    return *error;
                auto readBuffer = [&](const RasterBufferRange &range, FrameBufferUseKind kind, uint64_t extra = 0,
                                      ShaderStageFlags stages = ShaderStageFlagBit::VS, const ShaderResource *resource = nullptr) {
                    if (extra > UINT64_MAX - range.offset || !ValidBuffer(range.buffer, range.offset + extra, range.size))
                        return false;
                    const auto &input = data.buffers[range.buffer.index];
                    const auto  usage = input.transient ? input.transient->usage : input.usage;
                    if (usage && !usage.TestBit(FrameBufferUseUsage(kind)))
                        return false;
                    access.reads.push_back({range.buffer.index, {range.offset + extra, range.offset + extra + range.size}});
                    access.resources.buffers.push_back({{range.buffer, range.offset + extra, range.size},
                                                        kind,
                                                        FrameAccessMode::READ,
                                                        stages,
                                                        resource ? resource->access : ShaderResourceAccess::READ_ONLY,
                                                        resource ? resource->bufferKind : ShaderBufferKind::NONE,
                                                        resource ? resource->elementStride : 0});
                    return true;
                };
                const auto &r        = draw.scissor;
                const bool  indirect = draw.indirect.has_value();
                const auto *refl     = data.FindShaderReflection(draw.shader);
                if (!draw.shader.IsValid() || !refl || (!indirect && !draw.indexed && (!draw.command.vertexCount || !draw.command.instanceCount)))
                    return rdg_detail::MakeCompileError("Invalid raster draw");
                if (draw.vertices.size() > MAX_VERTEX_BINDINGS || draw.attributes.size() > 16 ||
                    bufferCount + sampledImageCount + samplerCount > 32 || draw.depth.compare >= CompareOp::END ||
                    (draw.depth.write && !draw.depth.test) || ((draw.depth.test || draw.depth.write) && !raster.depth))
                    return rdg_detail::MakeCompileError("Invalid raster input budget or depth state");
                if (draw.depth.test && raster.depth->load == LoadOp::DONT_CARE)
                    return rdg_detail::MakeCompileError("Depth test reads undefined depth");
                if (raster.depth && raster.depth->readOnly && draw.depth.write)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Read-only depth attachment rejects depth writes"};
                if (!draw.blendStates.empty() && draw.blendStates.size() != colors.count)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster draw blendStates count must match color attachment count"};
                if (indirect) {
                    const auto &value = *draw.indirect;
                    if (!value.drawCount || !value.arguments.size || value.arguments.offset % 4)
                        return rdg_detail::MakeCompileError("Invalid indirect draw declaration");
                    if (draw.indexed) {
                        const auto &command = draw.indexed->command;
                        if (command.indexCount || command.firstIndex || command.vertexOffset || command.firstInstance)
                            return rdg_detail::MakeCompileError("Indirect indexed draw must not carry explicit command counts");
                    } else if (draw.command.vertexCount || draw.command.firstVertex || draw.command.firstInstance) {
                        return rdg_detail::MakeCompileError("Indirect draw must not carry explicit command counts");
                    }
                    const auto layout = ResolveIndirectArgumentLayout(draw.indexed ? IndirectCommandKind::DRAW_INDEXED : IndirectCommandKind::DRAW,
                                                                      value.drawCount, value.stride);
                    if (const auto *error = std::get_if<FrameError>(&layout))
                        return *error;
                    if (std::get<IndirectArgumentLayout>(layout).size > value.arguments.size ||
                        !readBuffer(value.arguments, FrameBufferUseKind::INDIRECT, 0, ShaderStageFlags{}))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid indirect draw argument range"), value.arguments.buffer,
                                          value.arguments.offset, value.arguments.size);
                }
                if (draw.indexed) {
                    const auto &indexed = *draw.indexed;
                    const auto  bytes   = indexed.type == IndexType::U16 ? 2u : 4u;
                    if ((indexed.type != IndexType::U16 && indexed.type != IndexType::U32) || indexed.range.offset % bytes ||
                        indexed.range.size < bytes || indexed.range.size > UINT32_MAX || !readBuffer(indexed.range, FrameBufferUseKind::INDEX))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid index input range"), indexed.range.buffer, indexed.range.offset,
                                          indexed.range.size);
                    if (!indirect && (!indexed.command.indexCount || !indexed.command.instanceCount ||
                                      (uint64_t(indexed.command.firstIndex) + indexed.command.indexCount) * bytes > indexed.range.size))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid index input range"), indexed.range.buffer, indexed.range.offset,
                                          indexed.range.size);
                }
                for (const auto &stream : draw.vertices) {
                    if (!stream.stride || stream.stride > 2048 || stream.range.size > UINT32_MAX || stream.range.offset % 4 || stream.stride % 4 ||
                        stream.rate >= VertexInputRate::END || stream.range.size < stream.stride ||
                        !readBuffer(stream.range, FrameBufferUseKind::VERTEX))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid vertex input range/stride"), stream.range.buffer, stream.range.offset,
                                          stream.range.size);
                    if (indirect)
                        continue;
                    const auto instanceCount = draw.indexed ? draw.indexed->command.instanceCount : draw.command.instanceCount;
                    const auto firstInstance = draw.indexed ? draw.indexed->command.firstInstance : draw.command.firstInstance;
                    if ((stream.rate == VertexInputRate::PER_INSTANCE &&
                         (uint64_t(firstInstance) + instanceCount) * stream.stride > stream.range.size) ||
                        (!draw.indexed && stream.rate == VertexInputRate::PER_VERTEX &&
                         (uint64_t(draw.command.firstVertex) + draw.command.vertexCount) * stream.stride > stream.range.size))
                        return WithBuffer(rdg_detail::MakeCompileError("Draw exceeds vertex/instance range"), stream.range.buffer,
                                          stream.range.offset, stream.range.size);
                }
                for (size_t a = 0; a < draw.attributes.size(); ++a) {
                    const auto &attr         = draw.attributes[a];
                    const bool  integerSlots = attr.format == Format::U_RGBA8;
                    if (!integerSlots && (attr.format < Format::F_R32 || attr.format > Format::F_RGBA32))
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Raster supports float and U_RGBA8 vertex attributes"};
                    const auto bytes = integerSlots ? 4u : static_cast<uint32_t>(attr.format) * 4;
                    if (attr.binding >= draw.vertices.size() || attr.location >= 16 || attr.offset % 4 || attr.semantic.empty() ||
                        attr.semantic.size() > 64 || attr.semantic.find('\0') != std::string::npos ||
                        attr.offset > draw.vertices[attr.binding].stride || bytes > draw.vertices[attr.binding].stride - attr.offset)
                        return rdg_detail::MakeCompileError("Invalid vertex attribute");
                    for (size_t b = 0; b < a; ++b)
                        if (draw.attributes[b].location == attr.location ||
                            (draw.attributes[b].semantic == attr.semantic && draw.attributes[b].semanticIndex == attr.semanticIndex))
                            return rdg_detail::MakeCompileError("Duplicate vertex attribute");
                }

                const auto &shaderInfo = GetCachedRasterShader(draw.shader, *refl);
                if (auto error = ValidatePushConstants(draw.pushConstants, *refl, ShaderStageFlagBit::VS | ShaderStageFlagBit::FS))
                    return error;

                std::array<uint32_t, MAX_SHADER_SETS> occupiedMask{};
                std::array<uint32_t, MAX_SHADER_SETS> matchedMask{};
                std::array<uint32_t, MAX_SHADER_SETS> matchedUniformMask{};
                auto                                  bind = [&](uint32_t set, uint32_t binding) {
                    if (set >= MAX_SHADER_SETS || binding >= 32 || (occupiedMask[set] & (1u << binding)) != 0u)
                        return false;
                    occupiedMask[set] |= (1u << binding);
                    return true;
                };
                std::optional<FrameError> deferredBindingError;
                auto                      recordBindingError = [&](FrameError err) {
                    if (!deferredBindingError)
                        deferredBindingError = std::move(err);
                };

                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    const auto &use = draw.groups[set];
                    if (!use.group)
                        continue;
                    for (const auto &overrideUse : use.bufferUses)
                        if (overrideUse.access != FrameAccessMode::READ)
                            recordBindingError(rdg_detail::MakeCompileError("Raster buffer group use must be read-only"));
                    for (const auto &overrideUse : use.imageUses)
                        if (overrideUse.access != FrameAccessMode::READ)
                            recordBindingError(rdg_detail::MakeCompileError("Raster image group use must be read-only"));
                    const auto &groupData = use.group->GetData();

                    for (const auto &binding : groupData.buffers) {
                        uint32_t dynamicOffset = 0;
                        if (!use.bufferUses.empty()) {
                            for (const auto &ov : use.bufferUses) {
                                if (ov.binding == binding.binding) {
                                    dynamicOffset = ov.dynamicOffset;
                                    break;
                                }
                            }
                        }
                        const auto *resource = shaderInfo.lookup.Find(set, binding.binding);
                        if (binding.kind == FrameBufferBindingKind::UNIFORM) {
                            if (!bind(set, binding.binding) || binding.range.size > 65536 ||
                                !readBuffer(binding.range, FrameBufferUseKind::UNIFORM, dynamicOffset,
                                            resource ? resource->stages : ShaderStageFlags{}, resource))
                                return WithBuffer(rdg_detail::MakeCompileError("Invalid uniform input range/set"), binding.range.buffer,
                                                  binding.range.offset, binding.range.size);
                            if (resource && (resource->type == ShaderResourceType::UNIFORM_BUFFER ||
                                             resource->type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC)) {
                                if (resource->type == ShaderResourceType::UNIFORM_BUFFER && dynamicOffset != 0) {
                                    recordBindingError(FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                                                  "Missing uniform binding or unexpected dynamic offset set=" + std::to_string(set) +
                                                                      " binding=" + std::to_string(binding.binding) +
                                                                      " type=" + std::to_string(static_cast<uint32_t>(resource->type))});
                                } else {
                                    matchedMask[set] |= (1u << binding.binding);
                                    matchedUniformMask[set] |= (1u << binding.binding);
                                    if ((shaderInfo.blockMask[set] & (1u << binding.binding)) != 0u &&
                                        binding.range.size < shaderInfo.blockMinSizes[set][binding.binding]) {
                                        recordBindingError(rdg_detail::MakeCompileError("Uniform range does not cover reflected block"));
                                    }
                                }
                            }
                        } else if (binding.kind == FrameBufferBindingKind::STORAGE) {
                            if (!bind(set, binding.binding) || dynamicOffset != 0 ||
                                !readBuffer(binding.range, FrameBufferUseKind::STORAGE, 0, resource ? resource->stages : ShaderStageFlags{},
                                            resource))
                                return WithBuffer(rdg_detail::MakeCompileError("Invalid storage input range/set"), binding.range.buffer,
                                                  binding.range.offset, binding.range.size);
                            if (resource && resource->type == ShaderResourceType::STORAGE_BUFFER) {
                                if (!binding.range.size || !resource->elementStride || (binding.range.size % resource->elementStride) != 0 ||
                                    (binding.range.offset % resource->elementStride) != 0) {
                                    recordBindingError(rdg_detail::MakeCompileError("Missing storage binding or incompatible element range"));
                                } else {
                                    matchedMask[set] |= (1u << binding.binding);
                                }
                            }
                        } else {
                            recordBindingError(rdg_detail::MakeCompileError("Raster buffer group requires an explicit descriptor kind"));
                        }
                    }

                    for (const auto &binding : groupData.images) {
                        const auto *resource = shaderInfo.lookup.Find(set, binding.binding);
                        if (binding.kind == FrameImageBindingKind::SAMPLED) {
                            bool attachmentFeedback = !bind(set, binding.binding) || !ValidImage(binding.image) ||
                                                      (raster.depth && !raster.depth->readOnly && binding.image == raster.depth->image) ||
                                                      (raster.depth && raster.depth->resolve && binding.image == raster.depth->resolve->image);
                            for (uint32_t i = 0; !attachmentFeedback && i < colors.count; ++i)
                                attachmentFeedback = binding.image == colors.attachments[i].image ||
                                                     (colors.attachments[i].resolve && binding.image == colors.attachments[i].resolve->image);
                            if (attachmentFeedback)
                                return WithImage(rdg_detail::MakeCompileError("Invalid sampled image binding or attachment feedback"), binding.image,
                                                 binding.view);
                            const auto    &sampled            = data.images[binding.image.index].descriptor;
                            const uint32_t expectedComponents = GetImageFormatInfo(sampled.format).components;
                            if (sampled.format == PixelFormat::D32) {
                                if (!resource || resource->type != ShaderResourceType::SAMPLED_IMAGE ||
                                    resource->texture.scalarType != ShaderScalarType::FLOAT || resource->texture.components != 1)
                                    return rdg_detail::MakeCompileError("Depth sampling requires a float scalar texture binding");
                            } else if (resource) {
                                const bool componentOk = sampled.format == PixelFormat::R11G11B10_UFLOAT
                                                             ? (resource->texture.components == 3 || resource->texture.components == 4)
                                                             : (resource->texture.components == expectedComponents);
                                if (resource->texture.scalarType != ShaderScalarType::FLOAT || !componentOk)
                                    return rdg_detail::MakeCompileError("Sampled image format component count does not match shader texture binding");
                            }
                            auto resolved = ResolveRasterImageView(binding.view, sampled);
                            if (const auto *error = std::get_if<FrameError>(&resolved))
                                return *error;
                            const auto &view = std::get<RasterImageView>(resolved);
                            if (const auto error = ChargeAccessWork(uint64_t(view.layerCount) * view.mipCount))
                                return WithImage(*error, binding.image, view);
                            access.resources.images.push_back({binding.image,
                                                               {view.baseMip, view.mipCount, view.baseLayer, view.layerCount},
                                                               FrameImageUseKind::SAMPLED,
                                                               FrameAccessMode::READ,
                                                               resource ? resource->stages : ShaderStageFlags{}});
                            for (uint32_t layer = view.baseLayer; layer < view.baseLayer + view.layerCount; ++layer) {
                                const auto  first   = uint64_t(layer) * sampled.mipLevels + view.baseMip;
                                const auto &offsets = imageOffsets[binding.image.index];
                                access.reads.push_back({imageBase + binding.image.index, {offsets[first], offsets[first + view.mipCount]}});
                            }
                            if (resource && resource->type == ShaderResourceType::SAMPLED_IMAGE) {
                                if (resource->texture.arrayed != (binding.view.type == ImageViewType::VIEW_2D_ARRAY))
                                    recordBindingError(
                                        rdg_detail::MakeCompileError("Missing sampled image binding or shader/view dimension mismatch"));
                                else
                                    matchedMask[set] |= (1u << binding.binding);
                            }
                        } else if (binding.kind == FrameImageBindingKind::INPUT_ATTACHMENT) {
                            if (!bind(set, binding.binding) || !ValidImage(binding.image))
                                return WithImage(rdg_detail::MakeCompileError("Invalid input attachment binding"), binding.image, binding.view);
                            if (!resource || resource->type != ShaderResourceType::INPUT_ATTACHMENT)
                                return WithImage(rdg_detail::MakeCompileError("Input attachment binding requires INPUT_ATTACHMENT shader reflection"),
                                                 binding.image, binding.view);
                            const auto passInput = std::ranges::find_if(raster.inputAttachments, [&](const RasterInputAttachment &item) {
                                return item.slot == resource->inputAttachmentIndex;
                            });
                            if (passInput == raster.inputAttachments.end())
                                return WithImage(rdg_detail::MakeCompileError("Shader input attachment index has no matching pass inputAttachment"),
                                                 binding.image, binding.view);
                            if (binding.image != passInput->image || binding.view.type != ImageViewType::VIEW_2D ||
                                binding.view.baseMip != passInput->view.mip || (binding.view.mipCount && binding.view.mipCount != 1) ||
                                binding.view.baseLayer != passInput->view.layer || binding.view.layerCount != 1)
                                return WithImage(rdg_detail::MakeCompileError("Input attachment draw binding does not match pass inputAttachment"),
                                                 binding.image, binding.view);
                            const auto    &desc               = data.images[binding.image.index].descriptor;
                            const uint32_t expectedComponents = GetImageFormatInfo(desc.format).components;
                            if (resource->texture.multisampled != (desc.samples != SampleCount::X1) ||
                                resource->texture.scalarType != ShaderScalarType::FLOAT ||
                                (resource->texture.components != expectedComponents && resource->texture.components != 4))
                                return WithImage(
                                    rdg_detail::MakeCompileError("Input attachment format or sample count does not match shader reflection"),
                                    binding.image, binding.view);
                            matchedMask[set] |= (1u << binding.binding);
                        } else {
                            recordBindingError(rdg_detail::MakeCompileError("Raster image group requires a sampled or input-attachment descriptor"));
                        }
                    }

                    for (const auto &binding : groupData.samplers) {
                        if (!bind(set, binding.binding) || !binding.sampler.IsValid() || !data.FindSamplerDesc(binding.sampler))
                            return rdg_detail::MakeCompileError("Invalid or unregistered sampler binding");
                        const auto *resource = shaderInfo.lookup.Find(set, binding.binding);
                        if (resource && resource->type == ShaderResourceType::SAMPLER)
                            matchedMask[set] |= (1u << binding.binding);
                    }
                }

                if (deferredBindingError)
                    return deferredBindingError;
                if (shaderInfo.error)
                    return shaderInfo.error;
                if (refl->resources.size() != bufferCount + sampledImageCount + inputAttCount + samplerCount)
                    return rdg_detail::MakeCompileError("Raster bindings do not match shader reflection");
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    if (matchedMask[set] != shaderInfo.expectedMask[set])
                        return rdg_detail::MakeCompileError("Raster bindings do not match shader reflection");
                    if ((matchedUniformMask[set] & shaderInfo.blockMask[set]) != shaderInfo.blockMask[set])
                        return rdg_detail::MakeCompileError("Uniform range does not cover reflected block");
                }
                const auto validBlend = [](const BlendState &blend) {
                    return blend.writeMask <= 0xF && blend.srcColor < BlendFactor::END && blend.dstColor < BlendFactor::END &&
                           blend.srcAlpha < BlendFactor::END && blend.dstAlpha < BlendFactor::END && blend.colorBlendOp < BlendOp::END &&
                           blend.alphaBlendOp < BlendOp::END;
                };
                if (!validBlend(draw.blend))
                    return rdg_detail::MakeCompileError("Invalid raster blend state");
                for (const auto &blend : draw.blendStates)
                    if (!validBlend(blend))
                        return rdg_detail::MakeCompileError("Invalid raster blend state");
                if (r.offset.x < 0 || r.offset.y < 0 || uint32_t(r.offset.x) >= extent.width || uint32_t(r.offset.y) >= extent.height ||
                    r.extent.width > extent.width - r.offset.x || r.extent.height > extent.height - r.offset.y ||
                    ((!r.extent.width || !r.extent.height) && (r.extent.width || r.extent.height || r.offset.x || r.offset.y)))
                    return rdg_detail::MakeCompileError("Invalid draw scissor");

                return {};
            }

            std::optional<FrameError> CollectAccess(const BufferCopyPass &copy, Accesses &access)
            {
                if (!ValidBuffer(copy.source, copy.sourceOffset, copy.size))
                    return WithBuffer(rdg_detail::MakeCompileError("Invalid buffer copy source range"), copy.source, copy.sourceOffset, copy.size);
                if (!ValidBuffer(copy.destination, copy.destinationOffset, copy.size) || copy.source == copy.destination)
                    return WithBuffer(rdg_detail::MakeCompileError("Invalid buffer copy destination range or same-buffer copy"), copy.destination,
                                      copy.destinationOffset, copy.size);
                const auto srcUsage = data.buffers[copy.source.index].transient ? data.buffers[copy.source.index].transient->usage
                                                                                : data.buffers[copy.source.index].usage;
                const auto dstUsage = data.buffers[copy.destination.index].transient ? data.buffers[copy.destination.index].transient->usage
                                                                                     : data.buffers[copy.destination.index].usage;
                if ((srcUsage && !srcUsage.TestBit(BufferUsageFlagBit::TRANSFER_SRC)) ||
                    (dstUsage && !dstUsage.TestBit(BufferUsageFlagBit::TRANSFER_DST)))
                    return WithBuffer(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Buffer copy requires matching transfer usage"}, copy.destination,
                                      copy.destinationOffset, copy.size);
                if (const auto error = ChargeAccessWork(2))
                    return *error;
                access.reads.push_back({copy.source.index, {copy.sourceOffset, copy.sourceOffset + copy.size}});
                access.writes.push_back({copy.destination.index, {copy.destinationOffset, copy.destinationOffset + copy.size}});
                access.defines = access.writes;
                access.resources.buffers.push_back({{copy.source, copy.sourceOffset, copy.size}, FrameBufferUseKind::COPY_SOURCE});
                access.resources.buffers.push_back(
                    {{copy.destination, copy.destinationOffset, copy.size}, FrameBufferUseKind::COPY_DESTINATION, FrameAccessMode::WRITE});

                return {};
            }

            std::optional<FrameError> CollectAccess(const BufferImageCopyPass &copy, Accesses &access)
            {
                const auto           &region      = copy.region;
                const auto           &subresource = region.subRange;
                const RasterImageView view{ImageViewType::VIEW_2D, subresource.level, 1, subresource.baseLayer, subresource.layers};
                if (!ValidImage(copy.image) || copy.direction >= ImageCopyDirection::END)
                    return WithImage(rdg_detail::MakeCompileError("Invalid image copy handle/direction"), copy.image, view);
                const auto &desc       = data.images[copy.image.index].descriptor;
                const bool  uploadCopy = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
                if (subresource.level >= desc.mipLevels || subresource.baseLayer >= desc.arrayLayers || !subresource.layers ||
                    subresource.layers > desc.arrayLayers - subresource.baseLayer)
                    return WithImage(rdg_detail::MakeCompileError("Invalid image copy mip/layer"), copy.image, view);
                const auto width  = std::max(1u, desc.extent.width >> subresource.level);
                const auto height = std::max(1u, desc.extent.height >> subresource.level);
                if (!region.imageExtent.width || !region.imageExtent.height || region.imageExtent.depth != 1 || region.imageOffset.x < 0 ||
                    region.imageOffset.y < 0 || region.imageOffset.z || uint32_t(region.imageOffset.x) >= width ||
                    uint32_t(region.imageOffset.y) >= height || region.imageExtent.width > width - region.imageOffset.x ||
                    region.imageExtent.height > height - region.imageOffset.y)
                    return WithImage(rdg_detail::MakeCompileError("Invalid image copy extent/offset"), copy.image, view);
                const bool compressed = rdg_detail::IsCompressedSampledFormat(desc.format);
                if (desc.samples != SampleCount::X1 || (!rdg_detail::IsColorAttachmentFormat(desc.format) && !compressed) ||
                    subresource.layers != 1 || (subresource.aspectMask && subresource.aspectMask != AspectFlagBit::COLOR_BIT))
                    return FrameError{FrameErrorCode::UNSUPPORTED,
                                      "Image copies require one RGBA8/BGRA8/RGBA16_FLOAT/RGBA32_FLOAT/R32_FLOAT/BC5/BC7/ASTC color mip/layer"};
                if ((region.bufferRowLength && region.bufferRowLength < region.imageExtent.width) ||
                    (region.bufferImageHeight && region.bufferImageHeight < region.imageExtent.height))
                    return WithImage(rdg_detail::MakeCompileError("Image copy buffer pitch is smaller than the rectangle"), copy.image, view);
                const auto    &fmtInfo    = GetImageFormatInfo(desc.format);
                const uint32_t bw         = std::max(1u, fmtInfo.blockWidth);
                const uint32_t bh         = std::max(1u, fmtInfo.blockHeight);
                const uint32_t texelBytes = fmtInfo.blockSize;
                if (compressed) {
                    const bool badX = (uint32_t(region.imageOffset.x) % bw != 0) ||
                                      ((region.imageExtent.width % bw != 0) && (uint32_t(region.imageOffset.x) + region.imageExtent.width != width));
                    const bool badY =
                        (uint32_t(region.imageOffset.y) % bh != 0) ||
                        ((region.imageExtent.height % bh != 0) && (uint32_t(region.imageOffset.y) + region.imageExtent.height != height));
                    if (badX || badY)
                        return WithImage(rdg_detail::MakeCompileError("Compressed image copy requires block-aligned offset and extent"), copy.image,
                                         view);
                }
                const uint64_t blocksX   = (uint64_t(region.imageExtent.width) + bw - 1) / bw;
                const uint64_t blocksY   = (uint64_t(region.imageExtent.height) + bh - 1) / bh;
                const uint64_t pitchCols = region.bufferRowLength ? ((uint64_t(region.bufferRowLength) + bw - 1) / bw) : blocksX;
                const uint64_t rowBytes  = blocksX * texelBytes;
                const uint64_t rowPitch  = pitchCols * texelBytes;
                if (rowPitch > INT32_MAX)
                    return WithImage(rdg_detail::MakeCompileError("Image copy row pitch exceeds the supported byte range"), copy.image, view);
                const uint64_t bytes = (blocksY - 1) * rowPitch + rowBytes;
                if (region.bufferOffset % texelBytes || !ValidBuffer(copy.buffer, region.bufferOffset, bytes))
                    return WithBuffer(rdg_detail::MakeCompileError("Invalid image copy buffer range/alignment"), copy.buffer, region.bufferOffset,
                                      bytes);
                const auto unit        = subresource.baseLayer * desc.mipLevels + subresource.level;
                const auto imageOffset = imageOffsets[copy.image.index][unit] + uint64_t(region.imageOffset.y) * width + region.imageOffset.x;
                const auto bufferRows  = rowPitch == rowBytes ? 1u : static_cast<uint32_t>(blocksY);
                const auto imageRows   = region.imageExtent.width == width ? 1u : region.imageExtent.height;
                if (const auto error = ChargeAccessWork(uint64_t(bufferRows) + imageRows))
                    return WithImage(*error, copy.image, view);
                if (!desc.usage.TestBit(uploadCopy ? ImageUsageFlagBit::TRANSFER_DST : ImageUsageFlagBit::TRANSFER_SRC))
                    return WithImage(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image copy requires matching transfer image usage"}, copy.image,
                                     view);
                const auto bufUsage = data.buffers[copy.buffer.index].transient ? data.buffers[copy.buffer.index].transient->usage
                                                                                : data.buffers[copy.buffer.index].usage;
                if (bufUsage && !bufUsage.TestBit(uploadCopy ? BufferUsageFlagBit::TRANSFER_SRC : BufferUsageFlagBit::TRANSFER_DST))
                    return WithBuffer(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image copy requires matching transfer buffer usage"}, copy.buffer,
                                      region.bufferOffset, bytes);
                auto &bufferUses = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE ? access.reads : access.writes;
                auto &imageUses  = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE ? access.writes : access.reads;
                for (uint32_t row = 0; row < bufferRows; ++row) {
                    const auto first = region.bufferOffset + row * rowPitch;
                    const auto count = bufferRows == 1 ? bytes : rowBytes;
                    bufferUses.push_back({copy.buffer.index, {first, first + count}});
                    const bool upload = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
                    access.resources.buffers.push_back({{copy.buffer, first, count},
                                                        upload ? FrameBufferUseKind::COPY_SOURCE : FrameBufferUseKind::COPY_DESTINATION,
                                                        upload ? FrameAccessMode::READ : FrameAccessMode::WRITE});
                }
                for (uint32_t row = 0; row < imageRows; ++row) {
                    const auto     first = imageOffset + uint64_t(row) * width;
                    const uint64_t count = imageRows == 1 ? uint64_t(region.imageExtent.width) * region.imageExtent.height : region.imageExtent.width;
                    imageUses.push_back({imageBase + copy.image.index, {first, first + count}});
                }
                access.defines    = access.writes;
                const bool upload = copy.direction == ImageCopyDirection::BUFFER_TO_IMAGE;
                access.resources.images.push_back({copy.image,
                                                   {subresource.level, 1, subresource.baseLayer, 1},
                                                   upload ? FrameImageUseKind::COPY_DESTINATION : FrameImageUseKind::COPY_SOURCE,
                                                   upload ? FrameAccessMode::WRITE : FrameAccessMode::READ});

                return {};
            }

            std::optional<FrameError> CollectAccess(const FrameComputePass &compute, Accesses &access)
            {
                const auto *refl = data.FindShaderReflection(compute.shader);
                if (!compute.shader.IsValid() || !refl)
                    return rdg_detail::MakeCompileError("Compute pass requires a shader");
                if (const auto error = ValidateBindingGroups(compute.shader, compute.groups))
                    return *error;
                const auto bindings = ResolveComputeBindings(compute);
                if (auto error = rdg_detail::ValidateComputeBindings(compute, *refl, bindings))
                    return *error;
                const FrameBindingLookup<ShaderResource> resources(refl->resources);
                for (const auto &binding : bindings.buffers) {
                    const auto *resource = resources.Find(binding.set, binding.binding);
                    if (!resource)
                        return rdg_detail::MakeCompileError("Missing compute buffer reflection");
                    const bool uniform =
                        resource->type == ShaderResourceType::UNIFORM_BUFFER || resource->type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                    if (auto error = AddDeclaredBuffer(access, binding, true,
                                                       uniform ? FrameBufferBindingKind::UNIFORM : FrameBufferBindingKind::STORAGE, resource))
                        return *error;
                }
                for (const auto &binding : bindings.images) {
                    const auto *resource = resources.Find(binding.set, binding.binding);
                    if (!resource)
                        return rdg_detail::MakeCompileError("Missing compute image reflection");
                    if (!ValidImage(binding.image))
                        return WithImage(rdg_detail::MakeCompileError("Invalid compute image binding"), binding.image, binding.view);
                    const auto     format             = data.images[binding.image.index].descriptor.format;
                    const uint32_t expectedComponents = GetImageFormatInfo(format).components;
                    const bool allowPackedRgbSampled = format == PixelFormat::R11G11B10_UFLOAT && resource->type == ShaderResourceType::SAMPLED_IMAGE;
                    const bool componentOk = allowPackedRgbSampled ? (resource->texture.components == 3 || resource->texture.components == 4)
                                                                   : (resource->texture.components == expectedComponents);
                    if (expectedComponents != 4 && (resource->texture.scalarType != ShaderScalarType::FLOAT || !componentOk))
                        return WithImage(
                            rdg_detail::MakeCompileError("Sampled/storage image format component count does not match shader texture binding"),
                            binding.image, binding.view);
                    if (auto error = AddDeclaredImage(access, binding, true, resource->type == ShaderResourceType::STORAGE_IMAGE, resource->stages))
                        return *error;
                }
                for (const auto &binding : bindings.samplers) {
                    if (!binding.sampler.IsValid() || !data.FindSamplerDesc(binding.sampler))
                        return rdg_detail::MakeCompileError("Invalid or unregistered compute sampler binding");
                }
                if (const auto *indirect = std::get_if<ComputeIndirectDispatch>(&compute.dispatch)) {
                    const auto &arguments = indirect->arguments;
                    if (!ValidBuffer(arguments.buffer, arguments.offset, arguments.size))
                        return rdg_detail::MakeCompileError("Invalid indirect dispatch argument range");
                    const auto &argBuf   = data.buffers[arguments.buffer.index];
                    const auto  argUsage = argBuf.transient ? argBuf.transient->usage : argBuf.usage;
                    if (argUsage && !argUsage.TestBit(BufferUsageFlagBit::INDIRECT))
                        return WithBuffer(FrameError{FrameErrorCode::INVALID_ARGUMENT, "Indirect dispatch buffer lacks indirect usage"},
                                          arguments.buffer, arguments.offset, arguments.size);
                    if (const auto error = ChargeAccessWork(1))
                        return WithBuffer(*error, arguments.buffer, arguments.offset, arguments.size);
                    // Indirect dispatch may run zero workgroups at runtime; do not cull upstream writes.
                    access.preservesPreviousWrites = true;
                    access.reads.push_back({arguments.buffer.index, {arguments.offset, arguments.offset + arguments.size}});
                    access.resources.buffers.push_back({arguments, FrameBufferUseKind::INDIRECT, FrameAccessMode::READ});
                }
                if (auto error = rdg_detail::ValidatePassKinds(data, access.resources))
                    return *error;

                return {};
            }

            std::optional<FrameError> CollectAccess(const ClearImagePass &clear, Accesses &access)
            {
                if (!ValidImage(clear.image))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid clear image handle"};
                const auto &desc    = data.images[clear.image.index].descriptor;
                const bool  isDepth = desc.format == PixelFormat::D32;
                const bool  isColor = rdg_detail::IsColorAttachmentFormat(desc.format);
                if (!isColor && !isDepth)
                    return FrameError{FrameErrorCode::UNSUPPORTED, "ClearImagePass requires a supported color or D32 image"};
                if (isColor && !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ClearImagePass color target requires RENDER_TARGET usage"};
                if (isDepth &&
                    (!desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL) || !std::isfinite(clear.depth) || clear.depth < 0.f || clear.depth > 1.f))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ClearImagePass depth target requires DEPTH_STENCIL usage and valid depth"};
                const auto       &range          = clear.range;
                const AspectFlags expectedAspect = isDepth ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
                if (!range.levels || !range.layers || range.baseLevel >= desc.mipLevels || range.levels > desc.mipLevels - range.baseLevel ||
                    range.baseLayer >= desc.arrayLayers || range.layers > desc.arrayLayers - range.baseLayer ||
                    (range.aspectMask && range.aspectMask != expectedAspect))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid ClearImagePass subresource range"};
                if (const auto error = ChargeAccessWork(uint64_t(range.levels) * range.layers))
                    return WithImage(*error, clear.image);
                const auto &offsets = imageOffsets[clear.image.index];
                for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer) {
                    const auto first = uint64_t(layer) * desc.mipLevels + range.baseLevel;
                    const Use  use{imageBase + clear.image.index, {offsets[first], offsets[first + range.levels]}};
                    access.writes.push_back(use);
                    access.defines.push_back(use);
                }
                access.resources.images.push_back({clear.image,
                                                   {range.baseLevel, range.levels, range.baseLayer, range.layers, expectedAspect},
                                                   isDepth ? FrameImageUseKind::DEPTH_ATTACHMENT : FrameImageUseKind::COLOR_ATTACHMENT,
                                                   FrameAccessMode::WRITE});
                return {};
            }

            std::optional<FrameError> CollectAccess(const FrameRasterPass &raster, Accesses &access)
            {
                const auto resolvedColors = ResolveColorAttachments(raster);
                if (const auto *error = std::get_if<FrameError>(&resolvedColors))
                    return *error;
                const auto &colors   = std::get<ResolvedRasterColors>(resolvedColors);
                const bool  hasColor = colors.count > 0;
                if ((!hasColor && !raster.depth) || (raster.depth && !ValidImage(raster.depth->image)) || raster.draws.size() > 4096)
                    return rdg_detail::MakeCompileError("Invalid raster attachment or draw budget");
                uint64_t attachmentWork =
                    colors.count + (raster.depth ? 1u : 0u) + (raster.depth && raster.depth->resolve ? 1u : 0u) + raster.inputAttachments.size();
                for (uint32_t i = 0; i < colors.count; ++i)
                    if (colors.attachments[i].resolve)
                        ++attachmentWork;
                if (const auto error = ChargeAccessWork(attachmentWork))
                    return *error;

                std::vector<std::pair<uint32_t, uint32_t>> attachmentSubresources;
                const auto                                 claimSubresource = [&](uint32_t imageIndex, uint32_t subresource) {
                    for (const auto &[existingImg, existingSub] : attachmentSubresources)
                        if (existingImg == imageIndex && existingSub == subresource)
                            return false;
                    attachmentSubresources.emplace_back(imageIndex, subresource);
                    return true;
                };

                Extent2D                                                        extent{};
                SampleCount                                                     samples = SampleCount::X1;
                bool                                                            hasRef  = false;
                std::array<ResolvedRasterAttachmentView, MAX_COLOR_ATTACHMENTS> colorViews{};
                for (uint32_t i = 0; i < colors.count; ++i) {
                    const auto &att = colors.attachments[i];
                    if (!ValidImage(att.image) || att.load >= LoadOp::END || att.store >= StoreOp::END)
                        return rdg_detail::MakeCompileError("Invalid raster attachment or draw budget");
                    const auto &desc = data.images[att.image.index].descriptor;
                    if (!rdg_detail::IsColorAttachmentFormat(desc.format) || !desc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                        return rdg_detail::MakeCompileError("Raster color requires a color render target");
                    auto resolved = ResolveRasterAttachmentView(att.view, desc);
                    if (const auto *error = std::get_if<FrameError>(&resolved))
                        return *error;
                    colorViews[i] = std::get<ResolvedRasterAttachmentView>(resolved);
                    if (!hasRef) {
                        extent  = colorViews[i].extent;
                        samples = desc.samples;
                        hasRef  = true;
                    } else if (colorViews[i].extent.width != extent.width || colorViews[i].extent.height != extent.height ||
                               desc.samples != samples) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster color attachments must match extent and sample count"};
                    }
                    if (!claimSubresource(att.image.index, colorViews[i].subresource))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster attachments cannot alias the same image subresource"};
                    if (att.resolve) {
                        const auto &resolve = *att.resolve;
                        if (!ValidImage(resolve.image) || desc.samples == SampleCount::X1 ||
                            (att.load == LoadOp::DONT_CARE && !DoesFullCoverageDefineColor(raster, i, extent, desc.format)))
                            return rdg_detail::MakeCompileError("Invalid color resolve source/target or undefined source contents");
                        const auto &resolveDesc = data.images[resolve.image.index].descriptor;
                        auto        resView     = ResolveRasterAttachmentView(resolve.view, resolveDesc);
                        if (const auto *error = std::get_if<FrameError>(&resView))
                            return *error;
                        const auto &view = std::get<ResolvedRasterAttachmentView>(resView);
                        if (!claimSubresource(resolve.image.index, view.subresource))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster attachments cannot alias the same image subresource"};
                        if (resolveDesc.samples != SampleCount::X1 || resolveDesc.format != desc.format || view.extent.width != extent.width ||
                            view.extent.height != extent.height || !resolveDesc.usage.TestBit(ImageUsageFlagBit::RENDER_TARGET))
                            return rdg_detail::MakeCompileError("Color resolve target must match format/extent and have one sample");
                        const auto &offsets = imageOffsets[resolve.image.index];
                        const Use   use{imageBase + resolve.image.index, {offsets[view.subresource], offsets[view.subresource + 1]}};
                        access.writes.push_back(use);
                        access.defines.push_back(use);
                        access.resources.images.push_back({resolve.image, view.range, FrameImageUseKind::COLOR_RESOLVE, FrameAccessMode::WRITE});
                    }
                }
                if (raster.depth) {
                    const auto &depth = *raster.depth;
                    if (!ValidImage(depth.image) || depth.load >= LoadOp::END || depth.store >= StoreOp::END || !std::isfinite(depth.clear) ||
                        depth.clear < 0.f || depth.clear > 1.f)
                        return rdg_detail::MakeCompileError("Invalid depth attachment");
                    if (depth.readOnly && (depth.load != LoadOp::LOAD || depth.store != StoreOp::STORE || depth.resolve.has_value()))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT,
                                          "Read-only depth attachment requires LoadOp::LOAD, StoreOp::STORE, and no resolve"};
                    const auto &desc          = data.images[depth.image.index].descriptor;
                    auto        depthResolved = ResolveRasterAttachmentView(depth.view, desc);
                    if (const auto *error = std::get_if<FrameError>(&depthResolved))
                        return *error;
                    const auto &view = std::get<ResolvedRasterAttachmentView>(depthResolved);
                    if (!hasRef) {
                        extent  = view.extent;
                        samples = desc.samples;
                        hasRef  = true;
                    }
                    if (desc.format != PixelFormat::D32 || !desc.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL))
                        return rdg_detail::MakeCompileError("Depth view does not match raster extent/format/sample count");
                    if (desc.samples != samples || view.extent.width != extent.width || view.extent.height != extent.height)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Depth view does not match raster extent/format/sample count"};
                    if (!claimSubresource(depth.image.index, view.subresource))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster attachments cannot alias the same image subresource"};
                    const auto &offsets = imageOffsets[depth.image.index];
                    const Use   use{imageBase + depth.image.index, {offsets[view.subresource], offsets[view.subresource + 1]}};
                    if (depth.readOnly) {
                        access.reads.push_back(use);
                        access.resources.images.push_back({depth.image, view.range, FrameImageUseKind::DEPTH_ATTACHMENT, FrameAccessMode::READ});
                    } else {
                        if (depth.load == LoadOp::LOAD)
                            access.reads.push_back(use);
                        access.writes.push_back(use);
                        if (depth.store == StoreOp::STORE && depth.load != LoadOp::DONT_CARE)
                            access.defines.push_back(use);
                        access.resources.images.push_back({depth.image, view.range, FrameImageUseKind::DEPTH_ATTACHMENT,
                                                           depth.load == LoadOp::LOAD ? FrameAccessMode::READ_WRITE : FrameAccessMode::WRITE});
                        if (depth.resolve) {
                            const auto &resolve = *depth.resolve;
                            if (!ValidImage(resolve.image) || desc.samples == SampleCount::X1 || depth.load == LoadOp::DONT_CARE ||
                                (resolve.mode != DepthResolveMode::MINIMUM && resolve.mode != DepthResolveMode::MAXIMUM))
                                return rdg_detail::MakeCompileError("Invalid depth resolve source, target or mode");
                            const auto &target   = data.images[resolve.image.index].descriptor;
                            auto        resolved = ResolveRasterAttachmentView(resolve.view, target);
                            if (const auto *error = std::get_if<FrameError>(&resolved))
                                return *error;
                            const auto &targetView = std::get<ResolvedRasterAttachmentView>(resolved);
                            if (!claimSubresource(resolve.image.index, targetView.subresource))
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster attachments cannot alias the same image subresource"};
                            if (target.format != PixelFormat::D32 || target.samples != SampleCount::X1 || target.memory != MemoryType::GPU_ONLY ||
                                !target.usage.TestBit(ImageUsageFlagBit::DEPTH_STENCIL) || targetView.extent.width != extent.width ||
                                targetView.extent.height != extent.height)
                                return rdg_detail::MakeCompileError("Depth resolve target must match D32 extent and have one sample");
                            const auto &targetOffsets = imageOffsets[resolve.image.index];
                            const Use   targetUse{imageBase + resolve.image.index,
                                                  {targetOffsets[targetView.subresource], targetOffsets[targetView.subresource + 1]}};
                            access.writes.push_back(targetUse);
                            access.defines.push_back(targetUse);
                            access.resources.images.push_back(
                                {resolve.image, targetView.range, FrameImageUseKind::DEPTH_RESOLVE, FrameAccessMode::WRITE});
                        }
                    }
                }

                if (raster.inputAttachments.size() > MAX_COLOR_ATTACHMENTS)
                    return rdg_detail::MakeCompileError("Input attachment count exceeds MAX_COLOR_ATTACHMENTS");
                bool usedInputSlots[MAX_COLOR_ATTACHMENTS]{};
                for (const auto &input : raster.inputAttachments) {
                    if (input.slot >= MAX_COLOR_ATTACHMENTS || usedInputSlots[input.slot] || !ValidImage(input.image))
                        return rdg_detail::MakeCompileError("Invalid or duplicate input attachment slot");
                    usedInputSlots[input.slot] = true;
                    const auto &imgEntry       = data.images[input.image.index];
                    const auto &desc           = imgEntry.descriptor;
                    if (!imgEntry.transient && !desc.usage.TestBit(ImageUsageFlagBit::INPUT_ATTACHMENT))
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Imported input attachment requires INPUT_ATTACHMENT usage"};
                    auto resolved = ResolveRasterAttachmentView(input.view, desc);
                    if (const auto *error = std::get_if<FrameError>(&resolved))
                        return *error;
                    const auto &view = std::get<ResolvedRasterAttachmentView>(resolved);
                    if (!hasRef || view.extent.width != extent.width || view.extent.height != extent.height || desc.samples != samples)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment must match raster extent and sample count"};
                    if (raster.depth && !raster.depth->readOnly && raster.depth->image == input.image && raster.depth->view.mip == input.view.mip &&
                        raster.depth->view.layer == input.view.layer)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment cannot alias writable depth attachment"};
                    if (raster.depth && raster.depth->resolve && raster.depth->resolve->image == input.image &&
                        raster.depth->resolve->view.mip == input.view.mip && raster.depth->resolve->view.layer == input.view.layer)
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment cannot alias depth resolve target"};
                    for (uint32_t i = 0; i < colors.count; ++i) {
                        if (colors.attachments[i].resolve && colors.attachments[i].resolve->image == input.image &&
                            colors.attachments[i].resolve->view.mip == input.view.mip &&
                            colors.attachments[i].resolve->view.layer == input.view.layer)
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Input attachment cannot alias color resolve target"};
                        if (colors.attachments[i].image == input.image && colorViews[i].subresource == view.subresource) {
                            if (colors.attachments[i].load != LoadOp::LOAD)
                                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Fetching a writable color attachment requires LoadOp::LOAD"};
                        }
                    }
                    const auto &offsets = imageOffsets[input.image.index];
                    const Use   use{imageBase + input.image.index, {offsets[view.subresource], offsets[view.subresource + 1]}};
                    access.reads.push_back(use);
                    access.resources.images.push_back(
                        {input.image, view.range, FrameImageUseKind::INPUT_ATTACHMENT, FrameAccessMode::READ, ShaderStageFlagBit::FS});
                }

                for (const auto &draw : raster.draws) {
                    if (auto error = CollectDraw(draw, raster, colors, extent, access))
                        return error;
                }

                for (uint32_t i = 0; i < colors.count; ++i) {
                    const auto &att          = colors.attachments[i];
                    const auto &desc         = data.images[att.image.index].descriptor;
                    const auto &colorOffsets = imageOffsets[att.image.index];
                    const Use   image{imageBase + att.image.index,
                                      {colorOffsets[colorViews[i].subresource], colorOffsets[colorViews[i].subresource + 1]}};
                    if (att.load == LoadOp::LOAD)
                        access.reads.push_back(image);
                    access.writes.push_back(image);
                    if (att.store == StoreOp::STORE && (att.load != LoadOp::DONT_CARE || DoesFullCoverageDefineColor(raster, i, extent, desc.format)))
                        access.defines.push_back(image);
                    access.resources.images.push_back({att.image, colorViews[i].range, FrameImageUseKind::COLOR_ATTACHMENT,
                                                       att.load == LoadOp::LOAD ? FrameAccessMode::READ_WRITE : FrameAccessMode::WRITE});
                }

                return {};
            }

            std::optional<FrameError> CollectPassAccesses()
            {
                for (uint32_t i = 0; i < data.passes.size(); ++i)
                    if (!std::visit([&](const auto &pass) { return CountDeclarations(pass); }, data.passes[i]))
                        return WithPass({FrameErrorCode::OUT_OF_MEMORY, "Frame resource declaration budget exceeded"}, i);
                accesses.resize(data.passes.size());
                for (size_t i = 0; i < data.passes.size(); ++i) {
                    auto      &access = accesses[i];
                    const auto error  = std::visit(
                        [&](const auto &pass) {
                            access.sideEffect = pass.sideEffect;
                            return CollectAccess(pass, access);
                        },
                        data.passes[i]);
                    if (error)
                        return WithPass(*error, static_cast<uint32_t>(i));
                    NormalizeUses(access.reads);
                    NormalizeUses(access.writes);
                    NormalizeUses(access.defines);
                }
                return {};
            }

            std::optional<FrameError> CollectExports()
            {
                for (const auto &root : data.exports) {
                    if (!ValidBuffer(root.buffer, root.offset, root.size))
                        return WithBuffer(rdg_detail::MakeCompileError("Invalid buffer export"), root.buffer, root.offset, root.size);
                    roots.push_back({root.buffer.index, {root.offset, root.offset + root.size}});
                }
                for (auto root : data.imageExports) {
                    if (!ValidImage(root))
                        return WithImage(rdg_detail::MakeCompileError("Invalid image export"), root);
                    roots.push_back({imageBase + root.index, {0, imageOffsets[root.index].back()}});
                }

                return {};
            }

            std::vector<bool> CullPasses() const
            {
                std::vector<bool>               live(data.passes.size(), false);
                std::vector<std::vector<Range>> needed(data.buffers.size() + data.images.size());
                for (auto root : roots)
                    InsertInterval(needed[root.resource], root.range);
                for (size_t i = accesses.size(); i-- > 0;) {
                    const auto &access = accesses[i];
                    live[i]            = access.sideEffect;
                    for (auto write : access.writes)
                        live[i] = live[i] || IntervalsOverlap(needed[write.resource], write.range);
                    if (!live[i])
                        continue;
                    if (!access.preservesPreviousWrites)
                        for (auto write : access.writes)
                            RemoveInterval(needed[write.resource], write.range);
                    for (auto read : access.reads)
                        InsertInterval(needed[read.resource], read.range);
                }

                return live;
            }

            FrameError ContentError(const char *reason, const Use &use) const
            {
                auto error = rdg_detail::MakeCompileError(reason);
                error.message += use.resource < imageBase ? " buffer=" : " image=";
                error.message += std::to_string(use.resource < imageBase ? use.resource : use.resource - imageBase) + " range=[" +
                                 std::to_string(use.range.begin) + "," + std::to_string(use.range.end) + ")";
                return error;
            }

            FrameGraphAnalysisResult ValidateContents(const std::vector<bool> &live)
            {
                std::vector<std::vector<Range>> defined(data.buffers.size() + data.images.size());
                std::vector<bool>               used(defined.size(), false);
                for (uint32_t i = 0; i < data.buffers.size(); ++i) {
                    if (data.buffers[i].initialized)
                        defined[i].push_back({0, data.buffers[i].size});
                    else
                        defined[i] = std::move(initialBuffers[i]);
                }
                for (uint32_t i = 0; i < data.images.size(); ++i)
                    defined[imageBase + i] = std::move(initialContents[i]);
                FrameGraphAnalysis result;
                result.bufferLifetimes.resize(data.buffers.size());
                result.imageLifetimes.resize(data.images.size());
                result.finalImageContents.resize(data.images.size());
                result.passResourceUses.resize(data.passes.size());
                auto touch = [&](uint32_t resource, uint32_t pass) {
                    auto &lifetime = resource < imageBase ? result.bufferLifetimes[resource] : result.imageLifetimes[resource - imageBase];
                    lifetime.first = std::min(lifetime.first, pass);
                    lifetime.last  = std::max(lifetime.last, pass);
                    used[resource] = true;
                };
                for (uint32_t i = 0; i < accesses.size(); ++i) {
                    if (!live[i])
                        continue;
                    const auto &access = accesses[i];
                    for (auto read : access.reads) {
                        if (!CoversInterval(defined[read.resource], read.range))
                            return WithPass(ContentError("Pass reads undefined contents", read), i);
                        touch(read.resource, i);
                    }
                    for (auto write : access.writes) {
                        RemoveInterval(defined[write.resource], write.range);
                        touch(write.resource, i);
                    }
                    for (auto write : access.defines)
                        InsertInterval(defined[write.resource], write.range);
                    result.livePasses.push_back(i);
                    result.passResourceUses[i] = std::move(accesses[i].resources);
                }
                for (auto root : roots) {
                    if (!CoversInterval(defined[root.resource], root.range))
                        return ContentError("Export reads undefined contents", root);
                    touch(root.resource, static_cast<uint32_t>(data.passes.size()));
                }
                for (uint32_t i = 0; i < data.buffers.size(); ++i)
                    if (used[i])
                        result.usedBuffers.push_back(i);
                uint32_t remainingRanges = MAX_FRAME_IMAGE_INITIAL_RANGES;
                for (uint32_t i = 0; i < data.images.size(); ++i) {
                    if (!used[imageBase + i])
                        continue;
                    result.usedImages.push_back(i);
                    if (data.images[i].transient)
                        continue;
                    auto &ranges = defined[imageBase + i];
                    if (ranges.size() > remainingRanges)
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Final image content range budget exceeded"};
                    remainingRanges -= static_cast<uint32_t>(ranges.size());
                    result.finalImageContents[i] = std::make_shared<const std::vector<ImageContentSpan>>(std::move(ranges));
                }
                return result;
            }

            const FrozenFrameGraph            &graph;
            const FrameGraphData              &data;
            const uint32_t                     imageBase;
            std::vector<std::vector<Range>>    initialBuffers, initialContents;
            std::vector<std::vector<uint64_t>> imageOffsets;
            std::vector<Accesses>              accesses;
            std::vector<Use>                   roots;
            uint64_t                           declarationsRemaining = MAX_FRAME_RESOURCE_DECLARATIONS;
            uint64_t                           accessWorkRemaining   = MAX_FRAME_ACCESS_WORK;
            std::unordered_map<ShaderHandle, CachedRasterShader, BackendHandleHash<ShaderHandleTag>> rasterShaderCache;
            std::unordered_set<const FrameBindingGroup *>                                            validatedRasterGroups;
        };
    } // namespace

    namespace rdg_detail {
        // Cross-DLL process-wide invocation counter stored in Environment so host tests observe DLL compiles.
        class AnalyzeFrameGraphCounter final : public Singleton<AnalyzeFrameGraphCounter> {
        public:
            std::atomic<uint64_t> count{0};

        private:
            friend class Singleton<AnalyzeFrameGraphCounter>;
            AnalyzeFrameGraphCounter() = default;
        };
    } // namespace rdg_detail

    FrameGraphAnalysisResult AnalyzeFrameGraph(const FrozenFrameGraph &graph) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        rdg_detail::AnalyzeFrameGraphCounter::Get()->count.fetch_add(1u, std::memory_order_relaxed);
        return FrameGraphAnalyzer(graph).Analyze();
    }

    uint64_t GetAnalyzeFrameGraphInvocationCount() noexcept
    {
        const auto *counter = rdg_detail::AnalyzeFrameGraphCounter::TryGet();
        return counter != nullptr ? counter->count.load(std::memory_order_relaxed) : 0u;
    }

} // namespace sky::aurora
