//
// Unified image cook configuration driven by `configs/cook_targets.jsonc` and per-asset overrides.
//

#pragma once

#include <aurora/cook/image/ImageTypes.h>

#include <cstdint>
#include <string>

namespace sky::aurora::cook {

    enum class ImageEncode : uint32_t {
        NONE,
        BC7,
        ASTC,
        END,
    };

    struct ImageBuildConfig {
        ImageEncode encode      = ImageEncode::NONE;
        bool        srgb        = true;
        Quality     quality     = Quality::FAST;
        uint32_t    block       = 4; // ASTC block size (4, 6, or 8)
        uint32_t    maxSize     = 0; // 0 == unlimited
        bool        generateMip = true;

        bool IsCompressed() const
        {
            return encode != ImageEncode::NONE;
        }
    };

    bool ValidateImageCookSettings(const ImageBuildConfig &config, std::string &error);

} // namespace sky::aurora::cook
