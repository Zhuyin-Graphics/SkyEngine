#include "GraphAnalysisInternal.h"

#include <aurora/rdg/GraphIntervalSet.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <tuple>

namespace sky::aurora {
    namespace rdg_detail {
        std::variant<FrameError, RasterImageView> NormalizeImageView(RasterImageView view, const Image::Descriptor &image, const char *rangeError)
        {
            if (view.baseMip >= image.mipLevels || view.baseLayer >= image.arrayLayers || !view.layerCount ||
                view.layerCount > image.arrayLayers - view.baseLayer || view.mipCount > image.mipLevels - view.baseMip)
                return MakeCompileError(rangeError);
            if (view.type == ImageViewType::VIEW_2D && (image.arrayLayers != 1 || view.layerCount != 1))
                return FrameError{FrameErrorCode::UNSUPPORTED, "Array images require an array view even for a single layer"};
            if (!view.mipCount)
                view.mipCount = image.mipLevels - view.baseMip;
            return view;
        }
    } // namespace rdg_detail

    std::variant<FrameError, ResolvedRasterColors> ResolveColorAttachments(const FrameRasterPass &pass) noexcept
    {
        const bool           hasLegacy    = pass.color != GraphImageHandle{};
        const bool           hasLegacyAux = pass.colorResolve.has_value() || pass.colorView != RasterAttachmentView{};
        ResolvedRasterColors result;
        if (!pass.colors.empty()) {
            if (hasLegacy || hasLegacyAux)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster pass cannot mix colors with legacy color fields"};
            if (pass.colors.size() > MAX_COLOR_ATTACHMENTS)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Raster pass exceeds MAX_COLOR_ATTACHMENTS"};
            result.count = static_cast<uint32_t>(pass.colors.size());
            bool usedSlots[MAX_COLOR_ATTACHMENTS]{};
            for (uint32_t i = 0; i < result.count; ++i) {
                auto       att  = pass.colors[i];
                const auto slot = att.slot == UINT32_MAX ? i : att.slot;
                if (slot >= MAX_COLOR_ATTACHMENTS || usedSlots[slot])
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid or duplicate color attachment slot"};
                usedSlots[slot]       = true;
                att.slot              = slot;
                result.attachments[i] = std::move(att);
            }
            return result;
        }
        if (hasLegacy) {
            result.count          = 1;
            result.attachments[0] = RasterColorAttachment{pass.color, pass.load, pass.store, pass.clear, pass.colorView, pass.colorResolve, 0};
            return result;
        }
        if (hasLegacyAux)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Depth-only raster pass cannot declare color view or resolve"};
        return result;
    }

    bool HasColorLocalRead(const FrameRasterPass &pass) noexcept
    {
        if (pass.inputAttachments.empty())
            return false;
        const auto  resolved = ResolveColorAttachments(pass);
        const auto *colors   = std::get_if<ResolvedRasterColors>(&resolved);
        if (!colors)
            return false;
        for (const auto &in : pass.inputAttachments) {
            for (uint32_t i = 0; i < colors->count; ++i) {
                const auto &c = colors->attachments[i];
                if (c.image == in.image && c.view == in.view)
                    return true;
            }
        }
        return false;
    }

    std::variant<FrameError, IndirectArgumentLayout> ResolveIndirectArgumentLayout(IndirectCommandKind kind, uint32_t count, uint32_t stride) noexcept
    {
        uint32_t commandSize = 0;
        switch (kind) {
        case IndirectCommandKind::DRAW: commandSize = sizeof(CmdDrawLinear); break;
        case IndirectCommandKind::DRAW_INDEXED: commandSize = sizeof(CmdDrawIndexed); break;
        case IndirectCommandKind::DISPATCH: commandSize = sizeof(CmdDispatch); break;
        default: return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid indirect command kind"};
        }
        if (!count || (kind == IndirectCommandKind::DISPATCH && count != 1))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid indirect command count"};
        const uint32_t effectiveStride = stride ? stride : commandSize;
        if (effectiveStride < commandSize || effectiveStride % 4)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid indirect command stride"};
        if (count - 1 > (UINT64_MAX - commandSize) / effectiveStride)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Indirect command range overflows"};
        return IndirectArgumentLayout{effectiveStride, uint64_t(count - 1) * effectiveStride + commandSize};
    }

    std::variant<FrameError, std::vector<BufferContentRange>> ResolveInitializedBufferContents(const FrameGraphBuffer &buffer) noexcept
    {
        if (!buffer.size || !IsValidFrameBufferState(buffer.initial) || !IsValidFrameBufferState(buffer.final) ||
            buffer.initializedRanges.size() > MAX_BUFFER_INITIAL_RANGES || (buffer.initialized && !buffer.initializedRanges.empty()) ||
            (buffer.transient && (buffer.initialized || !buffer.initializedRanges.empty())))
            return rdg_detail::MakeCompileError("Invalid buffer initialization declaration");
        if (buffer.initialized)
            return std::vector<BufferContentRange>{{0, buffer.size}};
        auto ranges = buffer.initializedRanges;
        for (const auto &range : ranges)
            if (!range.size || range.offset >= buffer.size || range.size > buffer.size - range.offset)
                return rdg_detail::MakeCompileError("Invalid initialized buffer range");
        CoalesceBufferContentRanges(ranges);
        return ranges;
    }

    bool ImageBoundaryState::operator==(const ImageBoundaryState &other) const noexcept
    {
        if (layouts.index() == other.layouts.index())
            return layouts == other.layouts;
        const auto *uniform  = std::get_if<ImageLayout>(&layouts);
        const auto &values   = std::get<std::vector<ImageLayout>>(uniform ? other.layouts : layouts);
        const auto  expected = uniform ? *uniform : std::get<ImageLayout>(other.layouts);
        return !values.empty() && std::all_of(values.begin(), values.end(), [&](auto value) { return value == expected; });
    }

    std::optional<FrameError> ValidateImageBoundaryState(const ImageBoundaryState &state, uint64_t count, bool final) noexcept
    {
        if (!count || count > MAX_FRAME_IMAGE_SUBRESOURCES)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image boundary subresource budget exceeded"};
        const auto valid = [&](ImageLayout layout) { return layout < ImageLayout::END && (!final || layout != ImageLayout::UNDEFINED); };
        if (const auto *uniform = std::get_if<ImageLayout>(&state.layouts)) {
            if (!valid(*uniform))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid image boundary layout"};
        } else {
            const auto &values = std::get<std::vector<ImageLayout>>(state.layouts);
            if (values.size() != count || !std::all_of(values.begin(), values.end(), valid))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Image boundary table must define every mip and layer with a valid layout"};
        }
        return {};
    }

    std::variant<FrameError, ResolvedImageContents> ResolveInitializedImageContents(const FrameGraphImage &image, uint32_t rangeBudget) noexcept
    {
        rangeBudget          = std::min(rangeBudget, MAX_FRAME_IMAGE_INITIAL_RANGES);
        const auto    &desc  = image.descriptor;
        const uint64_t count = uint64_t(desc.mipLevels) * desc.arrayLayers;
        if (!count || count > MAX_FRAME_IMAGE_SUBRESOURCES || image.initializedRanges.size() + image.initializedRegions.size() > 256)
            return rdg_detail::MakeCompileError("Image subresource or initialization declaration budget exceeded");
        if (!desc.extent.width || !desc.extent.height || uint64_t(desc.extent.width) * desc.extent.height > UINT64_MAX / 4 ||
            desc.mipLevels > std::bit_width(std::max(desc.extent.width, desc.extent.height)))
            return rdg_detail::MakeCompileError("Invalid image content dimensions");
        if (auto error = ValidateImageBoundaryState(image.initial, count))
            return *error;
        if (auto error = ValidateImageBoundaryState(image.final, count, true))
            return *error;
        const bool partial = !image.initializedRanges.empty() || !image.initializedRegions.empty();
        if (image.initializedContents && (image.initialized || partial || image.transient))
            return rdg_detail::MakeCompileError("Normalized image contents exclude other initialization declarations");
        if ((partial && image.initialized) || ((image.initialized || partial) && (image.transient || image.initial == ImageLayout::UNDEFINED)))
            return rdg_detail::MakeCompileError("Invalid image initialization declaration");
        ResolvedImageContents result;
        auto                 &offsets = result.subresourceOffsets;
        offsets.reserve(static_cast<size_t>(count) + 1);
        offsets.push_back(0);
        for (uint32_t layer = 0; layer < desc.arrayLayers; ++layer)
            for (uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
                const uint64_t texels = uint64_t(std::max(1u, desc.extent.width >> mip)) * std::max(1u, desc.extent.height >> mip);
                if (texels > UINT64_MAX - offsets.back())
                    return rdg_detail::MakeCompileError("Image content address overflow");
                offsets.push_back(offsets.back() + texels);
            }
        auto reserveRanges = [&](uint32_t ranges) {
            if (ranges > rangeBudget - result.expandedRanges)
                return false;
            result.expandedRanges += ranges;
            return true;
        };
        if (image.initializedContents) {
            const auto &ranges = *image.initializedContents;
            if (ranges.size() > rangeBudget || !reserveRanges(static_cast<uint32_t>(ranges.size())))
                return rdg_detail::MakeCompileError("Initial image content range budget exceeded");
            uint64_t previousEnd = 0;
            for (size_t i = 0; i < ranges.size(); ++i) {
                const auto range = ranges[i];
                if (range.begin >= range.end || range.end > offsets.back() || (i && range.begin <= previousEnd))
                    return rdg_detail::MakeCompileError("Invalid normalized image content range");
                previousEnd = range.end;
            }
            result.ranges = ranges;
        }
        if (image.initialized) {
            if (!reserveRanges(1))
                return rdg_detail::MakeCompileError("Initial image content range budget exceeded");
            result.ranges.push_back({0, offsets.back()});
        }
        const AspectFlags aspect = desc.format == PixelFormat::D32 ? AspectFlagBit::DEPTH_BIT : AspectFlagBit::COLOR_BIT;
        for (const auto &range : image.initializedRanges) {
            if (range.aspectMask != aspect || !range.levels || !range.layers || range.baseLevel >= desc.mipLevels ||
                range.levels > desc.mipLevels - range.baseLevel || range.baseLayer >= desc.arrayLayers ||
                range.layers > desc.arrayLayers - range.baseLayer)
                return rdg_detail::MakeCompileError("Invalid initialized image range");
            if (!reserveRanges(range.layers))
                return rdg_detail::MakeCompileError("Initial image content range budget exceeded");
            for (uint32_t layer = range.baseLayer; layer < range.baseLayer + range.layers; ++layer) {
                const auto first = layer * desc.mipLevels + range.baseLevel;
                result.ranges.push_back({offsets[first], offsets[first + range.levels]});
            }
        }
        const bool compressedPartial = rdg_detail::IsCompressedSampledFormat(desc.format);
        if (!image.initializedRegions.empty() &&
            (desc.imageType != ImageType::IMAGE_2D || (!rdg_detail::IsColorAttachmentFormat(desc.format) && !compressedPartial) ||
             desc.extent.depth != 1 || desc.samples != SampleCount::X1))
            return FrameError{FrameErrorCode::UNSUPPORTED,
                              "Partial image contents require single-sample RGBA8/BGRA8/RGBA16_FLOAT/RGBA32_FLOAT/R32_FLOAT/BC5/BC7/ASTC 2D images"};
        const auto    &partialFmtInfo = GetImageFormatInfo(desc.format);
        const uint32_t partialBw      = std::max(1u, partialFmtInfo.blockWidth);
        const uint32_t partialBh      = std::max(1u, partialFmtInfo.blockHeight);
        for (const auto &region : image.initializedRegions) {
            if (region.mip >= desc.mipLevels || region.layer >= desc.arrayLayers)
                return rdg_detail::MakeCompileError("Invalid initialized image region subresource");
            const auto  width = std::max(1u, desc.extent.width >> region.mip), height = std::max(1u, desc.extent.height >> region.mip);
            const auto &rect = region.rectangle;
            if (rect.offset.x < 0 || rect.offset.y < 0 || !rect.extent.width || !rect.extent.height || uint32_t(rect.offset.x) >= width ||
                uint32_t(rect.offset.y) >= height || rect.extent.width > width - uint32_t(rect.offset.x) ||
                rect.extent.height > height - uint32_t(rect.offset.y))
                return rdg_detail::MakeCompileError("Invalid initialized image rectangle");
            if (compressedPartial) {
                const bool badX = (uint32_t(rect.offset.x) % partialBw != 0) ||
                                  ((rect.extent.width % partialBw != 0) && (uint32_t(rect.offset.x) + rect.extent.width != width));
                const bool badY = (uint32_t(rect.offset.y) % partialBh != 0) ||
                                  ((rect.extent.height % partialBh != 0) && (uint32_t(rect.offset.y) + rect.extent.height != height));
                if (badX || badY)
                    return rdg_detail::MakeCompileError("Compressed partial image contents require block-aligned offset and extent");
            }
            const bool fullWidth = rect.extent.width == width;
            if (!reserveRanges(fullWidth ? 1u : rect.extent.height))
                return rdg_detail::MakeCompileError("Initial image content range budget exceeded");
            const auto first = offsets[region.layer * desc.mipLevels + region.mip] + uint64_t(rect.offset.y) * width + rect.offset.x;
            if (fullWidth)
                result.ranges.push_back({first, first + uint64_t(width) * rect.extent.height});
            else
                for (uint32_t row = 0; row < rect.extent.height; ++row)
                    result.ranges.push_back({first + uint64_t(row) * width, first + uint64_t(row) * width + rect.extent.width});
        }
        CoalesceIntervals(result.ranges);
        auto span = result.ranges.begin();
        for (uint32_t subresource = 0; span != result.ranges.end() && subresource < count; ++subresource) {
            while (span != result.ranges.end() && span->end <= offsets[subresource])
                ++span;
            if (span != result.ranges.end() && span->begin < offsets[subresource + 1] && image.initial.At(subresource) == ImageLayout::UNDEFINED)
                return rdg_detail::MakeCompileError("Initialized texels require a defined initial layout on their subresource");
        }
        return result;
    }

    std::variant<FrameError, ResolvedRasterAttachmentView> ResolveRasterAttachmentView(const RasterAttachmentView &view,
                                                                                       const Image::Descriptor    &image) noexcept
    {
        if (image.imageType != ImageType::IMAGE_2D || (!rdg_detail::IsColorAttachmentFormat(image.format) && image.format != PixelFormat::D32) ||
            (image.samples != SampleCount::X1 &&
             ((image.format == PixelFormat::RGBA32_SFLOAT || image.format == PixelFormat::RG32_SFLOAT || image.format == PixelFormat::R32_SFLOAT) ||
              image.mipLevels != 1 ||
              (image.samples != SampleCount::X2 && image.samples != SampleCount::X4 && image.samples != SampleCount::X8))))
            return FrameError{FrameErrorCode::UNSUPPORTED,
                              "Raster attachments require supported RGBA8/RGBA16_FLOAT/RGBA32_FLOAT/R32_FLOAT/D32 2D samples"};
        if (!image.extent.width || !image.extent.height || image.extent.depth != 1 || view.mip >= image.mipLevels || view.mip >= 32 ||
            view.layer >= image.arrayLayers || uint64_t(image.mipLevels) * image.arrayLayers > MAX_FRAME_IMAGE_SUBRESOURCES)
            return rdg_detail::MakeCompileError("Invalid raster attachment view range");
        return ResolvedRasterAttachmentView{{view.mip, 1, view.layer, 1},
                                            {std::max(1u, image.extent.width >> view.mip), std::max(1u, image.extent.height >> view.mip)},
                                            view.layer * image.mipLevels + view.mip};
    }

    std::variant<FrameError, RasterImageView> ResolveRasterImageView(const RasterImageView &input, const Image::Descriptor &image) noexcept
    {
        if ((input.type != ImageViewType::VIEW_2D && input.type != ImageViewType::VIEW_2D_ARRAY) || image.imageType != ImageType::IMAGE_2D ||
            (!rdg_detail::IsColorAttachmentFormat(image.format) && !rdg_detail::IsCompressedSampledFormat(image.format) &&
             image.format != PixelFormat::D32) ||
            image.samples != SampleCount::X1 || !image.usage.TestBit(ImageUsageFlagBit::SAMPLED))
            return FrameError{FrameErrorCode::UNSUPPORTED,
                              "Raster sampling requires RGBA8/BGRA8/RGBA16_FLOAT/RGBA32_FLOAT/R32_FLOAT/BC5/BC7/ASTC/D32 2D/2D-array views"};
        return rdg_detail::NormalizeImageView(input, image, "Invalid sampled image view range");
    }

} // namespace sky::aurora
