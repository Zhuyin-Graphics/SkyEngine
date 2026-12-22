//
// Canonical shader/material field type vocabulary.
//

#pragma once

#include <cstdint>

namespace sky::aurora {

    enum class ShaderValueType : uint8_t {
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

    // Compatibility alias retained during incremental render-core migration.
    using RgFieldType = ShaderValueType;

} // namespace sky::aurora
