#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rhi/Core.h>
#include <aurora/rhi/ShaderReflection.h>

#include <cmath>
#include <cstdint>

namespace sky::aurora {

    inline constexpr bool IsValidMemoryType(MemoryType memory) noexcept
    {
        return memory == MemoryType::GPU_ONLY || memory == MemoryType::CPU_ONLY || memory == MemoryType::CPU_TO_GPU ||
               memory == MemoryType::GPU_TO_CPU;
    }

    inline constexpr bool IsValidImageType(ImageType type) noexcept
    {
        return type == ImageType::IMAGE_1D || type == ImageType::IMAGE_2D || type == ImageType::IMAGE_3D;
    }

    inline constexpr bool IsValidSampleCount(SampleCount samples) noexcept
    {
        return samples == SampleCount::X1 || samples == SampleCount::X2 || samples == SampleCount::X4 || samples == SampleCount::X8;
    }

    inline bool IsValidSamplerDesc(const BackendSamplerDesc &d) noexcept
    {
        return d.minFilter < Filter::END && d.magFilter < Filter::END && d.mipmapMode < MipFilter::END && d.addressModeU < WrapMode::END &&
               d.addressModeV < WrapMode::END && d.addressModeW < WrapMode::END && std::isfinite(d.minLod) && std::isfinite(d.maxLod) &&
               std::isfinite(d.maxAnisotropy) && d.minLod >= 0.f && d.maxLod >= d.minLod && (!d.anisotropyEnable || d.maxAnisotropy >= 1.f);
    }

    inline bool HasExplicitReflection(const ShaderReflection &r) noexcept
    {
        return !r.resources.empty() || !r.declarations.empty() || !r.blocks.empty() || !r.declaredBlocks.empty() || !r.pushConstants.empty() ||
               !r.vertexInputs.empty() || r.threadGroupSize[0] != 0 || r.threadGroupSize[1] != 0 || r.threadGroupSize[2] != 0;
    }

    inline constexpr bool IsDeviceLostError(const FrameError &error) noexcept
    {
        return error.code == FrameErrorCode::DEVICE_LOST || error.cause.code == GpuErrorCode::DEVICE_LOST;
    }

    inline constexpr bool IsPowerOfTwoU64(uint64_t value) noexcept
    {
        return value != 0u && (value & (value - 1u)) == 0u;
    }

    inline constexpr uint64_t AlignUpU64(uint64_t value, uint64_t alignment) noexcept
    {
        if (alignment <= 1u)
            return value;
        if ((alignment & (alignment - 1u)) == 0u) {
            const uint64_t mask = alignment - 1u;
            if (value > UINT64_MAX - mask)
                return UINT64_MAX;
            return (value + mask) & ~mask;
        }
        const uint64_t rem = value % alignment;
        if (rem == 0u)
            return value;
        const uint64_t add = alignment - rem;
        if (value > UINT64_MAX - add)
            return UINT64_MAX;
        return value + add;
    }

    inline constexpr uint64_t GcdU64(uint64_t a, uint64_t b) noexcept
    {
        while (b != 0u) {
            const uint64_t rem = a % b;
            a                  = b;
            b                  = rem;
        }
        return a;
    }

    inline constexpr uint64_t LcmU64(uint64_t a, uint64_t b) noexcept
    {
        if (a == 0u || b == 0u) {
            return 0u;
        }
        const uint64_t q = a / GcdU64(a, b);
        if (b > UINT64_MAX / q) {
            return UINT64_MAX;
        }
        return q * b;
    }

    inline constexpr bool CheckedAddU64(uint64_t a, uint64_t b, uint64_t &out) noexcept
    {
        if (b > UINT64_MAX - a) {
            return false;
        }
        out = a + b;
        return true;
    }

    inline constexpr bool CheckedMulU64(uint64_t a, uint64_t b, uint64_t &out) noexcept
    {
        if (a != 0u && b > UINT64_MAX / a) {
            return false;
        }
        out = a * b;
        return true;
    }

} // namespace sky::aurora
