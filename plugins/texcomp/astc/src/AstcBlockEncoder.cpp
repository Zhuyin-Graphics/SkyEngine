//
// ASTC block encoder backed by astc-encoder (see AstcBlockEncoder.h).
//

#include <texcomp/astc/AstcBlockEncoder.h>

#include <astcenc.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

// Pin the 4-arg astcenc_context_alloc ABI so third-party upgrades fail at compile time.
static_assert(std::is_invocable_r_v<astcenc_error,
                                    decltype(&astcenc_context_alloc),
                                    const astcenc_config *,
                                    unsigned int,
                                    astcenc_context **,
                                    const astcenc_context *>,
              "Unexpected astcenc API version: update AstcBlockEncoder to match the installed astcenc");

namespace sky::texcomp {

    namespace {

        constexpr uint32_t ASTC_BLOCK_BYTES     = 16u;
        constexpr uint32_t ASTC_ENCODER_VERSION = 1u;

        float QualityToAstc(aurora::cook::Quality quality)
        {
            switch (quality) {
            case aurora::cook::Quality::ULTRA_FAST: return ASTCENC_PRE_FASTEST;
            case aurora::cook::Quality::VERY_FAST: return ASTCENC_PRE_FAST;
            case aurora::cook::Quality::FAST: return ASTCENC_PRE_MEDIUM;
            case aurora::cook::Quality::BASIC: return ASTCENC_PRE_THOROUGH;
            case aurora::cook::Quality::SLOW: return ASTCENC_PRE_EXHAUSTIVE;
            case aurora::cook::Quality::END: break;
            }
            return ASTCENC_PRE_MEDIUM;
        }

        struct AstcContextGuard {
            astcenc_context *context = nullptr;

            ~AstcContextGuard()
            {
                if (context != nullptr) {
                    astcenc_context_free(context);
                }
            }
        };

        class AstcBlockEncoder final : public aurora::cook::IImageBlockEncoder {
        public:
            std::string_view GetEncoderId() const override
            {
                return "astcenc";
            }

            uint32_t GetEncoderVersion() const override
            {
                return ASTC_ENCODER_VERSION;
            }

            bool Supports(aurora::cook::ImageEncode encode) const override
            {
                return encode == aurora::cook::ImageEncode::ASTC;
            }

            bool Encode(const aurora::cook::ImageBlockEncodeRequest &request, std::string &error) const override
            {
                error.clear();
                if (request.encode != aurora::cook::ImageEncode::ASTC) {
                    error = "ASTC block encoder only supports ImageEncode::ASTC";
                    return false;
                }
                if (request.blockSize != 4u && request.blockSize != 6u && request.blockSize != 8u) {
                    error = "ASTC block encoder only supports block sizes 4, 6, or 8";
                    return false;
                }
                if (static_cast<uint32_t>(request.quality) >= static_cast<uint32_t>(aurora::cook::Quality::END)) {
                    error = "ASTC block encoder received out-of-range Quality";
                    return false;
                }
                if (request.srcPixels == nullptr || request.dstBlocks == nullptr) {
                    error = "ASTC block encoder requires non-null source and destination buffers";
                    return false;
                }
                if (request.width == 0 || request.height == 0 || (request.width % request.blockSize) != 0 ||
                    (request.height % request.blockSize) != 0) {
                    error = "ASTC block encoder requires non-zero dimensions that are multiples of blockSize";
                    return false;
                }

                const uint64_t tightRowBytes = static_cast<uint64_t>(request.width) * 4u;
                if (static_cast<uint64_t>(request.srcStride) < tightRowBytes) {
                    error = "ASTC block encoder source stride is smaller than width * 4";
                    return false;
                }

                const uint64_t blocksX       = request.width / request.blockSize;
                const uint64_t blocksY       = request.height / request.blockSize;
                const uint64_t requiredBytes = blocksX * blocksY * ASTC_BLOCK_BYTES;
                if (static_cast<uint64_t>(request.dstSize) < requiredBytes) {
                    error = "ASTC block encoder destination buffer is smaller than required block payload";
                    return false;
                }

                const uint8_t       *packedPixels = request.srcPixels;
                std::vector<uint8_t> repacked;
                if (static_cast<uint64_t>(request.srcStride) > tightRowBytes) {
                    repacked.resize(static_cast<size_t>(tightRowBytes) * request.height);
                    for (uint32_t y = 0; y < request.height; ++y) {
                        std::memcpy(repacked.data() + static_cast<size_t>(y) * tightRowBytes,
                                    request.srcPixels + static_cast<size_t>(y) * request.srcStride, static_cast<size_t>(tightRowBytes));
                    }
                    packedPixels = repacked.data();
                }

                astcenc_config        config  = {};
                const astcenc_profile profile = request.srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
                const unsigned int    flags   = ASTCENC_FLG_USE_PERCEPTUAL | ASTCENC_FLG_USE_ALPHA_WEIGHT;

                astcenc_error err =
                    astcenc_config_init(profile, request.blockSize, request.blockSize, 1u, QualityToAstc(request.quality), flags, &config);
                if (err != ASTCENC_SUCCESS) {
                    error = std::string("astcenc_config_init failed: ") + astcenc_get_error_string(err);
                    return false;
                }

                AstcContextGuard guard;
                err = astcenc_context_alloc(&config, 1u, &guard.context, nullptr);
                if (err != ASTCENC_SUCCESS) {
                    error = std::string("astcenc_context_alloc failed: ") + astcenc_get_error_string(err);
                    return false;
                }

                astcenc_image image = {};
                image.dim_x         = request.width;
                image.dim_y         = request.height;
                image.dim_z         = 1u;
                image.data_type     = ASTCENC_TYPE_U8;
                void *slice         = const_cast<uint8_t *>(packedPixels);
                image.data          = &slice;

                const astcenc_swizzle swizzle = {ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
                err = astcenc_compress_image(guard.context, &image, &swizzle, request.dstBlocks, static_cast<size_t>(requiredBytes), 0u);
                if (err != ASTCENC_SUCCESS) {
                    error = std::string("astcenc_compress_image failed: ") + astcenc_get_error_string(err);
                    return false;
                }
                return true;
            }
        };

    } // namespace

    std::shared_ptr<aurora::cook::IImageBlockEncoder> CreateAstcBlockEncoder()
    {
        return std::make_shared<AstcBlockEncoder>();
    }

} // namespace sky::texcomp
