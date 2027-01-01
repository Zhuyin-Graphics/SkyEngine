#pragma once

#include <aurora/rdg/FrameBindings.h>
#include <aurora/rdg/FrozenFrameGraph.h>

#include <optional>
#include <variant>

namespace sky::aurora::rdg_detail {

    inline bool IsColorAttachmentFormat(PixelFormat format) noexcept
    {
        return format == PixelFormat::R8_UNORM || format == PixelFormat::R16_SFLOAT || format == PixelFormat::RG16_SFLOAT ||
               format == PixelFormat::RG32_SFLOAT || format == PixelFormat::RGBA8_UNORM || format == PixelFormat::RGBA8_SRGB ||
               format == PixelFormat::BGRA8_UNORM || format == PixelFormat::BGRA8_SRGB || format == PixelFormat::RGBA16_SFLOAT ||
               format == PixelFormat::RGBA32_SFLOAT || format == PixelFormat::R32_SFLOAT || format == PixelFormat::R11G11B10_UFLOAT;
    }

    inline bool IsCompressedSampledFormat(PixelFormat format) noexcept
    {
        return format == PixelFormat::BC5_UNORM_BLOCK || format == PixelFormat::BC7_UNORM_BLOCK || format == PixelFormat::BC7_SRGB_BLOCK ||
               format == PixelFormat::ASTC_4x4_UNORM_BLOCK || format == PixelFormat::ASTC_4x4_SRGB_BLOCK ||
               format == PixelFormat::ASTC_6x6_UNORM_BLOCK || format == PixelFormat::ASTC_6x6_SRGB_BLOCK ||
               format == PixelFormat::ASTC_8x8_UNORM_BLOCK || format == PixelFormat::ASTC_8x8_SRGB_BLOCK;
    }

    inline FrameError MakeCompileError(const char *reason)
    {
        return {FrameErrorCode::COMPILE_FAILED, reason};
    }

    std::variant<FrameError, RasterImageView> NormalizeImageView(RasterImageView view, const Image::Descriptor &image, const char *rangeError);

    std::optional<FrameError> ValidatePassKinds(const FrameGraphData &data, const FramePassResourceUses &uses);

    std::optional<FrameError>
    ValidateComputeBindings(const FrameComputePass &pass, const ShaderReflection &reflection, const ComputeBindingDraft &bindings);

    std::optional<FrameError>
    ValidateRasterBindingsImpl(const RasterDraw &draw, const ShaderReflection &reflection, const RasterBindingDraft &bindings);

} // namespace sky::aurora::rdg_detail
