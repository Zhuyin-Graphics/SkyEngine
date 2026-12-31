//
// Blind specification tests for TexComp.BC (BcBlockEncoder) with bc7decomp decode verification.
//

#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageCompressor.h>
#include <aurora/cook/image/ImageProcess.h>
#include <aurora/cook/image/ImageTypes.h>
#include <bc7enc_rdo/bc7decomp.h>
#include <texcomp/bc/BcBlockEncoder.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::cook;

namespace {

    using EncoderIdReturn = decltype(std::declval<const IImageBlockEncoder &>().GetEncoderId());

    std::string_view ToStringView(EncoderIdReturn value)
    {
        if constexpr (std::is_same_v<EncoderIdReturn, const char *>) {
            return value != nullptr ? std::string_view(value) : std::string_view{};
        } else {
            return std::string_view(value);
        }
    }

    class ScopedEncoderRegistration {
    public:
        ScopedEncoderRegistration(ImageEncode inEncode, std::shared_ptr<IImageBlockEncoder> inEncoder)
            : encode(inEncode), encoder(std::move(inEncoder))
        {
            registered = ImageBlockEncoderRegistry::Get()->Register(encode, encoder);
        }

        ~ScopedEncoderRegistration()
        {
            Reset();
        }

        ScopedEncoderRegistration(const ScopedEncoderRegistration &)            = delete;
        ScopedEncoderRegistration &operator=(const ScopedEncoderRegistration &) = delete;

        bool IsRegistered() const
        {
            return registered;
        }

        bool Reset()
        {
            if (!registered) {
                return false;
            }
            registered = false;
            return ImageBlockEncoderRegistry::Get()->Unregister(encode, encoder);
        }

    private:
        ImageEncode                         encode = ImageEncode::NONE;
        std::shared_ptr<IImageBlockEncoder> encoder;
        bool                                registered = false;
    };

    std::vector<uint8_t> MakeSolidRgba(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
            pixels[i * 4u + 0u] = r;
            pixels[i * 4u + 1u] = g;
            pixels[i * 4u + 2u] = b;
            pixels[i * 4u + 3u] = a;
        }
        return pixels;
    }

    std::vector<uint8_t> MakeSmoothGradientRgba(uint32_t width, uint32_t height, uint32_t seed = 0u)
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        const uint32_t       maxX = std::max(1u, width - 1u);
        const uint32_t       maxY = std::max(1u, height - 1u);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t r   = (x * 240u) / maxX + (seed * 17u) % 16u;
                const uint32_t g   = (y * 240u) / maxY + (seed * 31u) % 16u;
                const uint32_t b   = 255u - (((x * 120u) / maxX) + ((y * 120u) / maxY));
                const size_t   idx = static_cast<size_t>(y * width + x) * 4u;
                pixels[idx + 0u]   = static_cast<uint8_t>(std::min(255u, r));
                pixels[idx + 1u]   = static_cast<uint8_t>(std::min(255u, g));
                pixels[idx + 2u]   = static_cast<uint8_t>(std::min(255u, b));
                pixels[idx + 3u]   = 255u;
            }
        }
        return pixels;
    }

    std::vector<uint8_t> MakeAlphaRampRgba(uint32_t width, uint32_t height)
    {
        auto           pixels = MakeSmoothGradientRgba(width, height, 3u);
        const uint32_t maxX   = std::max(1u, width - 1u);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t idx = static_cast<size_t>(y * width + x) * 4u;
                pixels[idx + 3u] = static_cast<uint8_t>((x * 255u) / maxX);
            }
        }
        return pixels;
    }

    bool DecodeBc7Surface(const uint8_t *blocks, uint32_t width, uint32_t height, std::vector<uint8_t> &outRgba)
    {
        if (blocks == nullptr || width == 0u || height == 0u || (width % 4u) != 0u || (height % 4u) != 0u) {
            return false;
        }
        outRgba.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u, 0u);
        const uint32_t blocksX = width / 4u;
        const uint32_t blocksY = height / 4u;
        for (uint32_t by = 0; by < blocksY; ++by) {
            for (uint32_t bx = 0; bx < blocksX; ++bx) {
                const uint8_t        *blockPtr = blocks + static_cast<size_t>(by * blocksX + bx) * 16u;
                bc7decomp::color_rgba decoded[16];
                if (!bc7decomp::unpack_bc7(blockPtr, decoded)) {
                    return false;
                }
                for (uint32_t py = 0; py < 4u; ++py) {
                    for (uint32_t px = 0; px < 4u; ++px) {
                        const bc7decomp::color_rgba &c   = decoded[py * 4u + px];
                        const size_t                 idx = static_cast<size_t>((by * 4u + py) * width + (bx * 4u + px)) * 4u;
                        outRgba[idx + 0u]                = c.r;
                        outRgba[idx + 1u]                = c.g;
                        outRgba[idx + 2u]                = c.b;
                        outRgba[idx + 3u]                = c.a;
                    }
                }
            }
        }
        return true;
    }

    double ComputeChannelPsnr(const std::vector<uint8_t> &ref, const std::vector<uint8_t> &test, uint32_t firstChannel, uint32_t channelCount)
    {
        const size_t pixelCount = ref.size() / 4u;
        double       sqErr      = 0.0;
        for (size_t i = 0; i < pixelCount; ++i) {
            for (uint32_t c = 0; c < channelCount; ++c) {
                const double diff = static_cast<double>(ref[i * 4u + firstChannel + c]) - static_cast<double>(test[i * 4u + firstChannel + c]);
                sqErr += diff * diff;
            }
        }
        const double mse = sqErr / static_cast<double>(pixelCount * static_cast<size_t>(channelCount));
        if (mse <= 1e-12) {
            return 99.0;
        }
        return 10.0 * std::log10((255.0 * 255.0) / mse);
    }

    ImageBlockEncodeRequest MakeValidBc7Request(const std::vector<uint8_t> &src,
                                                uint32_t                    width,
                                                uint32_t                    height,
                                                std::vector<uint8_t>       &dst,
                                                Quality                     quality  = Quality::FAST,
                                                bool                        srgb     = true,
                                                bool                        hasAlpha = false)
    {
        ImageBlockEncodeRequest req{};
        req.encode    = ImageEncode::BC7;
        req.quality   = quality;
        req.blockSize = 4u;
        req.srgb      = srgb;
        req.hasAlpha  = hasAlpha;
        req.srcPixels = src.data();
        req.srcStride = width * 4u;
        req.width     = width;
        req.height    = height;
        req.dstBlocks = dst.data();
        req.dstSize   = static_cast<uint32_t>(dst.size());
        return req;
    }

} // namespace

TEST(TexCompBcEncoderTest, MetadataAndCapabilitiesContract)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    EXPECT_EQ(ToStringView(encoder->GetEncoderId()), "bc7enc_rdo");
    EXPECT_GE(encoder->GetEncoderVersion(), 1u);
    EXPECT_TRUE(encoder->Supports(ImageEncode::BC7));
    EXPECT_FALSE(encoder->Supports(ImageEncode::NONE));
    EXPECT_FALSE(encoder->Supports(ImageEncode::ASTC));
    EXPECT_FALSE(encoder->Supports(ImageEncode::END));
    EXPECT_FALSE(encoder->Supports(static_cast<ImageEncode>(99u)));
    EXPECT_FALSE(encoder->Supports(static_cast<ImageEncode>(0xFFFFFFFFu)));
}

TEST(TexCompBcEncoderTest, RejectsInvalidParametersWithoutOutOfBoundsWrites)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    const std::vector<uint8_t> src8x8  = MakeSmoothGradientRgba(8u, 8u);
    constexpr uint8_t          kCanary = 0xA5u;

    auto expectRejected = [&](const ImageBlockEncodeRequest &badReq, std::vector<uint8_t> &guardedDst, const char *label) {
        SCOPED_TRACE(label);
        std::string error;
        EXPECT_FALSE(encoder->Encode(badReq, error));
        EXPECT_FALSE(error.empty());
        for (size_t i = 0; i < guardedDst.size(); ++i) {
            ASSERT_EQ(guardedDst[i], kCanary) << "Output buffer modified at byte " << i;
        }
    };

    // Non-BC7 encode enum values.
    for (const ImageEncode badEncode : {ImageEncode::NONE, ImageEncode::ASTC, ImageEncode::END, static_cast<ImageEncode>(77u)}) {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.encode               = badEncode;
        req.dstSize              = 64u;
        expectRejected(req, dst, "non-BC7 encode");
    }

    // Invalid Quality enum bounds.
    for (const Quality badQuality : {Quality::END, static_cast<Quality>(99u)}) {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.quality              = badQuality;
        req.dstSize              = 64u;
        expectRejected(req, dst, "invalid quality");
    }

    // Null source / destination pointers.
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.srcPixels            = nullptr;
        req.dstSize              = 64u;
        expectRejected(req, dst, "null srcPixels");
    }
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.dstBlocks            = nullptr;
        req.dstSize              = 64u;
        expectRejected(req, dst, "null dstBlocks");
    }
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.srcPixels            = nullptr;
        req.dstBlocks            = nullptr;
        req.dstSize              = 64u;
        expectRejected(req, dst, "null src and dst");
    }

    // Zero dimensions.
    for (const auto [w, h] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{0u, 4u}, {4u, 0u}, {0u, 0u}}}) {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.width                = w;
        req.height               = h;
        req.srcStride            = w * 4u;
        req.dstSize              = 64u;
        expectRejected(req, dst, "zero dimension");
    }

    // Non-multiple-of-4 dimensions.
    for (const auto [w, h] : std::array<std::pair<uint32_t, uint32_t>, 4>{{{5u, 4u}, {4u, 6u}, {1u, 1u}, {3u, 7u}}}) {
        const auto           src = MakeSolidRgba(w, h, 80u, 90u, 100u, 255u);
        std::vector<uint8_t> dst(128u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src, w, h, dst);
        req.dstSize              = 128u;
        expectRejected(req, dst, "non-multiple-of-4 dimension");
    }

    // srcStride < width * 4.
    for (const uint32_t badStride : {0u, 16u, 31u}) {
        std::vector<uint8_t> dst(32u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 4u, dst);
        req.srcStride            = badStride;
        req.dstSize              = 32u;
        expectRejected(req, dst, "srcStride < width * 4");
    }

    // Undersized dstSize with trailing canary check.
    {
        const auto           src4x4 = MakeSolidRgba(4u, 4u, 10u, 20u, 30u, 255u);
        std::vector<uint8_t> dst(16u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src4x4, 4u, 4u, dst);
        req.dstSize              = 0u;
        expectRejected(req, dst, "dstSize == 0 for 4x4");

        req.dstSize = 15u;
        expectRejected(req, dst, "dstSize == 15 for 4x4");
    }
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.dstSize              = 48u;
        expectRejected(req, dst, "dstSize == 48 for 8x8");

        req.dstSize = 63u;
        expectRejected(req, dst, "dstSize == 63 for 8x8");
    }

    // Oversized dstSize must succeed and leave trailing canary bytes untouched.
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidBc7Request(src8x8, 8u, 8u, dst);
        req.dstSize              = static_cast<uint32_t>(dst.size());
        std::string error;
        ASSERT_TRUE(encoder->Encode(req, error)) << error;
        for (size_t i = 64u; i < dst.size(); ++i) {
            ASSERT_EQ(dst[i], kCanary) << "Trailing canary overwritten at byte " << i;
        }
    }
}

TEST(TexCompBcEncoderTest, SolidColorsDecodeWithinTightTolerance)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    const std::array<std::array<uint8_t, 4>, 4> colors = {{
        {200u, 120u, 45u, 255u},
        {0u, 0u, 0u, 255u},
        {255u, 255u, 255u, 255u},
        {32u, 196u, 240u, 255u},
    }};

    for (const bool srgb : {false, true}) {
        for (const auto &c : colors) {
            const auto           src = MakeSolidRgba(8u, 8u, c[0], c[1], c[2], c[3]);
            std::vector<uint8_t> blocks(64u, 0u);
            auto                 req = MakeValidBc7Request(src, 8u, 8u, blocks, Quality::FAST, srgb, false);

            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;

            std::vector<uint8_t> decoded;
            ASSERT_TRUE(DecodeBc7Surface(blocks.data(), 8u, 8u, decoded));

            for (size_t i = 0; i < 64u; ++i) {
                for (uint32_t ch = 0; ch < 4u; ++ch) {
                    const int diff = std::abs(static_cast<int>(decoded[i * 4u + ch]) - static_cast<int>(c[ch]));
                    EXPECT_LE(diff, 3) << "pixel=" << i << " ch=" << ch << " srgb=" << srgb;
                }
            }
        }
    }
}

TEST(TexCompBcEncoderTest, SmoothGradientHighPsnrAcrossAllQualityTiersAndColorSpaces)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    constexpr uint32_t         kWidth    = 32u;
    constexpr uint32_t         kHeight   = 32u;
    constexpr uint32_t         kDstBytes = (kWidth / 4u) * (kHeight / 4u) * 16u;
    const std::vector<uint8_t> src       = MakeSmoothGradientRgba(kWidth, kHeight);

    const std::array<Quality, 5> tiers = {
        Quality::ULTRA_FAST, Quality::VERY_FAST, Quality::FAST, Quality::BASIC, Quality::SLOW,
    };

    for (const Quality quality : tiers) {
        for (const bool srgb : {false, true}) {
            SCOPED_TRACE("quality=" + std::to_string(static_cast<uint32_t>(quality)) + " srgb=" + (srgb ? "1" : "0"));

            std::vector<uint8_t> blocks(kDstBytes, 0u);
            const auto           req = MakeValidBc7Request(src, kWidth, kHeight, blocks, quality, srgb, false);

            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;

            std::vector<uint8_t> decoded;
            ASSERT_TRUE(DecodeBc7Surface(blocks.data(), kWidth, kHeight, decoded));

            const double rgbPsnr = ComputeChannelPsnr(src, decoded, 0u, 3u);
            EXPECT_GE(rgbPsnr, 32.0) << "RGB PSNR too low: " << rgbPsnr;

            for (size_t i = 0; i < static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight); ++i) {
                EXPECT_GE(decoded[i * 4u + 3u], 254u);
            }
        }
    }
}

TEST(TexCompBcEncoderTest, AlphaRampPreservesAlphaAndRgbFidelity)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    constexpr uint32_t         kWidth    = 16u;
    constexpr uint32_t         kHeight   = 16u;
    constexpr uint32_t         kDstBytes = (kWidth / 4u) * (kHeight / 4u) * 16u;
    const std::vector<uint8_t> src       = MakeAlphaRampRgba(kWidth, kHeight);

    for (const Quality quality : {Quality::FAST, Quality::BASIC}) {
        for (const bool srgb : {false, true}) {
            SCOPED_TRACE("quality=" + std::to_string(static_cast<uint32_t>(quality)) + " srgb=" + (srgb ? "1" : "0"));

            std::vector<uint8_t> blocks(kDstBytes, 0u);
            const auto           req = MakeValidBc7Request(src, kWidth, kHeight, blocks, quality, srgb, true);

            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;

            std::vector<uint8_t> decoded;
            ASSERT_TRUE(DecodeBc7Surface(blocks.data(), kWidth, kHeight, decoded));

            int maxAbsAlphaErr = 0;
            for (uint32_t y = 0; y < kHeight; ++y) {
                for (uint32_t x = 0; x < kWidth; ++x) {
                    const size_t idx  = static_cast<size_t>(y * kWidth + x) * 4u;
                    const int    diff = std::abs(static_cast<int>(decoded[idx + 3u]) - static_cast<int>(src[idx + 3u]));
                    maxAbsAlphaErr    = std::max(maxAbsAlphaErr, diff);
                    if (src[idx + 3u] == 0u) {
                        EXPECT_LE(decoded[idx + 3u], 4u);
                    }
                    if (src[idx + 3u] == 255u) {
                        EXPECT_GE(decoded[idx + 3u], 251u);
                    }
                }
            }

            const double alphaPsnr = ComputeChannelPsnr(src, decoded, 3u, 1u);
            const double rgbPsnr   = ComputeChannelPsnr(src, decoded, 0u, 3u);
            EXPECT_LE(maxAbsAlphaErr, 12);
            EXPECT_GE(alphaPsnr, 32.0) << "Alpha PSNR too low: " << alphaPsnr;
            EXPECT_GE(rgbPsnr, 30.0) << "RGB PSNR too low: " << rgbPsnr;
        }
    }
}

TEST(TexCompBcEncoderTest, NonTightSrcStrideProducesBitIdenticalOutput)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    constexpr uint32_t         kWidth    = 16u;
    constexpr uint32_t         kHeight   = 12u;
    constexpr uint32_t         kRowBytes = kWidth * 4u;
    constexpr uint32_t         kDstBytes = (kWidth / 4u) * (kHeight / 4u) * 16u;
    const std::vector<uint8_t> tightSrc  = MakeAlphaRampRgba(kWidth, kHeight);

    std::vector<uint8_t> tightBlocks(kDstBytes, 0u);
    {
        const auto  req = MakeValidBc7Request(tightSrc, kWidth, kHeight, tightBlocks, Quality::FAST, true, true);
        std::string error;
        ASSERT_TRUE(encoder->Encode(req, error)) << error;
    }

    for (const uint32_t extraStrideBytes : {32u, 7u}) {
        const uint32_t       paddedStride = kRowBytes + extraStrideBytes;
        std::vector<uint8_t> paddedSrc(static_cast<size_t>(paddedStride) * static_cast<size_t>(kHeight), 0u);
        for (uint32_t y = 0; y < kHeight; ++y) {
            std::memcpy(paddedSrc.data() + static_cast<size_t>(y) * paddedStride, tightSrc.data() + static_cast<size_t>(y) * kRowBytes, kRowBytes);
            for (uint32_t p = 0; p < extraStrideBytes; ++p) {
                paddedSrc[static_cast<size_t>(y) * paddedStride + kRowBytes + p] = static_cast<uint8_t>((0xD0u + y * 13u + p * 7u) & 0xFFu);
            }
        }

        std::vector<uint8_t> paddedBlocks(kDstBytes, 0u);
        auto                 req = MakeValidBc7Request(paddedSrc, kWidth, kHeight, paddedBlocks, Quality::FAST, true, true);
        req.srcStride            = paddedStride;

        std::string error;
        ASSERT_TRUE(encoder->Encode(req, error)) << error;
        EXPECT_EQ(paddedBlocks, tightBlocks) << "Mismatch for extraStrideBytes=" << extraStrideBytes;
    }
}

TEST(TexCompBcEncoderTest, DeterministicBitExactOutputAcrossRepeatedCalls)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    constexpr uint32_t         kWidth    = 32u;
    constexpr uint32_t         kHeight   = 32u;
    constexpr uint32_t         kDstBytes = (kWidth / 4u) * (kHeight / 4u) * 16u;
    const std::vector<uint8_t> imgA      = MakeAlphaRampRgba(kWidth, kHeight);
    const std::vector<uint8_t> imgB      = MakeSmoothGradientRgba(kWidth, kHeight, 5u);

    for (const Quality quality : {Quality::ULTRA_FAST, Quality::FAST, Quality::SLOW}) {
        std::vector<uint8_t> baseline(kDstBytes, 0u);
        {
            const auto  req = MakeValidBc7Request(imgA, kWidth, kHeight, baseline, quality, true, true);
            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;
        }

        for (int run = 0; run < 3; ++run) {
            std::vector<uint8_t> again(kDstBytes, 0x5Au);
            const auto           req = MakeValidBc7Request(imgA, kWidth, kHeight, again, quality, true, true);
            std::string          error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;
            EXPECT_EQ(again, baseline) << "Non-deterministic output at run=" << run;
        }

        std::vector<uint8_t> other(kDstBytes, 0u);
        {
            const auto  req = MakeValidBc7Request(imgB, kWidth, kHeight, other, quality, true, false);
            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;
        }
        EXPECT_NE(other, baseline);
    }
}

TEST(TexCompBcEncoderTest, ConcurrentMultiThreadedEncodingMatchesSingleThreadedBaseline)
{
    const auto encoder = sky::texcomp::CreateBcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    constexpr uint32_t kWidth    = 32u;
    constexpr uint32_t kHeight   = 32u;
    constexpr uint32_t kDstBytes = (kWidth / 4u) * (kHeight / 4u) * 16u;

    struct Workload {
        std::vector<uint8_t> pixels;
        Quality              quality;
        bool                 srgb;
        bool                 hasAlpha;
        std::vector<uint8_t> baseline;
    };

    std::vector<Workload> workloads = {
        {MakeSmoothGradientRgba(kWidth, kHeight, 1u), Quality::ULTRA_FAST, true, false, {}},
        {MakeAlphaRampRgba(kWidth, kHeight), Quality::VERY_FAST, false, true, {}},
        {MakeSmoothGradientRgba(kWidth, kHeight, 4u), Quality::FAST, true, false, {}},
        {MakeSolidRgba(kWidth, kHeight, 140u, 90u, 210u, 180u), Quality::BASIC, false, true, {}},
    };

    for (auto &w : workloads) {
        w.baseline.assign(kDstBytes, 0u);
        const auto  req = MakeValidBc7Request(w.pixels, kWidth, kHeight, w.baseline, w.quality, w.srgb, w.hasAlpha);
        std::string error;
        ASSERT_TRUE(encoder->Encode(req, error)) << error;
    }

    constexpr size_t      kThreadCount = 6u;
    std::atomic<bool>     start{false};
    std::atomic<uint32_t> failures{0u};

    std::vector<std::thread> threads;
    threads.reserve(kThreadCount);
    for (size_t t = 0; t < kThreadCount; ++t) {
        threads.emplace_back([&, t]() {
            const auto &w = workloads[t % workloads.size()];
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int iter = 0; iter < 3; ++iter) {
                std::vector<uint8_t> out(kDstBytes, 0u);
                const auto           req = MakeValidBc7Request(w.pixels, kWidth, kHeight, out, w.quality, w.srgb, w.hasAlpha);
                std::string          error;
                if (!encoder->Encode(req, error) || out != w.baseline) {
                    failures.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        });
    }

    start.store(true, std::memory_order_release);
    for (auto &th : threads) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0u);

    // Also validate concurrent creation + immediate encode across independent instances.
    std::atomic<bool>        startCreate{false};
    std::atomic<uint32_t>    createFailures{0u};
    std::vector<std::thread> createThreads;
    createThreads.reserve(4u);
    for (size_t t = 0; t < 4u; ++t) {
        createThreads.emplace_back([&, t]() {
            const auto &w = workloads[t % workloads.size()];
            while (!startCreate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const auto           localEnc = sky::texcomp::CreateBcBlockEncoder();
            std::vector<uint8_t> out(kDstBytes, 0u);
            const auto           req = MakeValidBc7Request(w.pixels, kWidth, kHeight, out, w.quality, w.srgb, w.hasAlpha);
            std::string          error;
            if (!localEnc || !localEnc->Encode(req, error) || out != w.baseline) {
                createFailures.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }
    startCreate.store(true, std::memory_order_release);
    for (auto &th : createThreads) {
        th.join();
    }
    EXPECT_EQ(createFailures.load(), 0u);
}

TEST(TexCompBcEncoderTest, EndToEndRegistryAndImageCompressorOnNonMultipleOfFour)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    {
        ScopedEncoderRegistration guard(ImageEncode::BC7, sky::texcomp::CreateBcBlockEncoder());
        ASSERT_TRUE(guard.IsRegistered());
        EXPECT_TRUE(registry->HasEncoder(ImageEncode::BC7));

        constexpr uint32_t kSrcW = 9u;
        constexpr uint32_t kSrcH = 9u;
        const auto         srcPx = MakeSmoothGradientRgba(kSrcW, kSrcH, 2u);

        auto image = ImageObject::CreateImage2D(kSrcW, kSrcH, PixelFormat::RGBA8_UNORM);
        image->FillMip0(srcPx.data(), static_cast<uint32_t>(srcPx.size()));

        ImageBuildConfig config;
        config.encode  = ImageEncode::BC7;
        config.quality = Quality::FAST;
        config.srgb    = true;

        auto compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
        ASSERT_EQ(compressed->format, PixelFormat::BC7_SRGB_BLOCK);

        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0u;
        payload.hasAlpha   = false;

        ImageCompressor compressor(payload);
        compressor.DoWork();

        ASSERT_TRUE(compressor.HasSucceeded()) << compressor.GetError();
        ASSERT_NE(compressed->mips[0].data, nullptr);
        // ceil(9/4) * ceil(9/4) * 16 = 3 * 3 * 16 = 144 bytes.
        ASSERT_EQ(compressed->mips[0].dataLength, 144u);

        std::vector<uint8_t> decoded12x12;
        ASSERT_TRUE(DecodeBc7Surface(compressed->mips[0].data.get(), 12u, 12u, decoded12x12));

        // Build edge-replicated 12x12 reference matching ImageCompressor padding contract.
        std::vector<uint8_t> expected12x12(12u * 12u * 4u, 0u);
        for (uint32_t y = 0; y < 12u; ++y) {
            const uint32_t sy = std::min(y, kSrcH - 1u);
            for (uint32_t x = 0; x < 12u; ++x) {
                const uint32_t sx     = std::min(x, kSrcW - 1u);
                const size_t   srcIdx = static_cast<size_t>(sy * kSrcW + sx) * 4u;
                const size_t   dstIdx = static_cast<size_t>(y * 12u + x) * 4u;
                std::memcpy(expected12x12.data() + dstIdx, srcPx.data() + srcIdx, 4u);
            }
        }

        const double psnr12x12 = ComputeChannelPsnr(expected12x12, decoded12x12, 0u, 3u);
        EXPECT_GE(psnr12x12, 30.0) << "End-to-end 9x9->12x12 BC7 PSNR too low: " << psnr12x12;
    }

    EXPECT_FALSE(registry->HasEncoder(ImageEncode::BC7));
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
