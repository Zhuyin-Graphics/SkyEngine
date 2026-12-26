//
// RHI-free cook image enums shared by ImageBuildConfig and the pixel pipeline.
//

#pragma once

#include <cstdint>

namespace sky::aurora::cook {

    enum class PixelType : uint32_t {
        U8,
        HALF,
        Float,
        END,
    };

    enum class MipGenType : uint32_t { Box, Kaiser, Lanczos3, END };

    enum class Quality : uint32_t { ULTRA_FAST, VERY_FAST, FAST, BASIC, SLOW, END };

} // namespace sky::aurora::cook
