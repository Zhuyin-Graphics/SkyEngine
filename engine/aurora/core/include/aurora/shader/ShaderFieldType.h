//
// Canonical shader/material field type vocabulary.
//

#pragma once

#include <cstdint>

namespace sky::aurora {

    enum class RgFieldType : uint8_t {
        FLOAT = 0,
        FLOAT2,
        FLOAT3,
        FLOAT4,
        MAT4,
        TEXTURE2D,
        TEXTURE_CUBE,
        SAMPLER,
        INT,
        UINT,
        BOOL,
        END,
    };

} // namespace sky::aurora
