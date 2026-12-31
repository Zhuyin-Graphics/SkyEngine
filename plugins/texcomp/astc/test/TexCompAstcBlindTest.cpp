//
// Blind specification tests for TexComp.ASTC (AstcBlockEncoder).
// Validates encoder contracts without ASTC decompression (decompressor disabled in thirdparty.json).
//

#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageCompressor.h>
#include <aurora/cook/image/ImageProcess.h>
#include <aurora/cook/image/ImageTypes.h>
#include <texcomp/astc/AstcBlockEncoder.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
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

    std::vector<uint8_t> MakeGradientRgba(uint32_t width, uint32_t height, uint32_t seed = 0u, bool varyAlpha = false)
    {
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        const uint32_t       maxX = std::max(1u, width - 1u);
        const uint32_t       maxY = std::max(1u, height - 1u);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t r   = (x * 220u) / maxX + ((seed * 29u) % 35u);
                const uint32_t g   = (y * 220u) / maxY + ((seed * 17u) % 35u);
                const uint32_t b   = 255u - (((x * 110u) / maxX) + ((y * 110u) / maxY));
                const uint8_t  a   = varyAlpha ? static_cast<uint8_t>((x * 255u) / maxX) : 255u;
                const size_t   idx = static_cast<size_t>(y * width + x) * 4u;
                pixels[idx + 0u]   = static_cast<uint8_t>(std::min(255u, r));
                pixels[idx + 1u]   = static_cast<uint8_t>(std::min(255u, g));
                pixels[idx + 2u]   = static_cast<uint8_t>(std::min(255u, b));
                pixels[idx + 3u]   = a;
            }
        }
        return pixels;
    }

    bool IsAllByte(const uint8_t *data, size_t size, uint8_t value)
    {
        for (size_t i = 0; i < size; ++i) {
            if (data[i] != value) {
                return false;
            }
        }
        return true;
    }

    ImageBlockEncodeRequest MakeValidAstcRequest(const std::vector<uint8_t> &src,
                                                 uint32_t                    width,
                                                 uint32_t                    height,
                                                 uint32_t                    blockSize,
                                                 std::vector<uint8_t>       &dst,
                                                 Quality                     quality  = Quality::FAST,
                                                 bool                        srgb     = true,
                                                 bool                        hasAlpha = false)
    {
        ImageBlockEncodeRequest req{};
        req.encode    = ImageEncode::ASTC;
        req.quality   = quality;
        req.blockSize = blockSize;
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

TEST(TexCompAstcEncoderTest, MetadataAndCapabilitiesContract)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    EXPECT_EQ(ToStringView(encoder->GetEncoderId()), "astcenc");
    EXPECT_GE(encoder->GetEncoderVersion(), 1u);
    EXPECT_TRUE(encoder->Supports(ImageEncode::ASTC));
    EXPECT_FALSE(encoder->Supports(ImageEncode::NONE));
    EXPECT_FALSE(encoder->Supports(ImageEncode::BC7));
    EXPECT_FALSE(encoder->Supports(ImageEncode::END));
    EXPECT_FALSE(encoder->Supports(static_cast<ImageEncode>(99u)));
    EXPECT_FALSE(encoder->Supports(static_cast<ImageEncode>(0xFFFFFFFFu)));
}

TEST(TexCompAstcEncoderTest, RejectsInvalidParametersWithoutOutOfBoundsWrites)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    const std::vector<uint8_t> src16x16 = MakeGradientRgba(16u, 16u);
    constexpr uint8_t          kCanary  = 0xA5u;

    auto expectRejected = [&](const ImageBlockEncodeRequest &badReq, const std::vector<uint8_t> &guardedDst, const char *label) {
        SCOPED_TRACE(label);
        std::string error;
        EXPECT_FALSE(encoder->Encode(badReq, error));
        EXPECT_FALSE(error.empty());
        for (size_t i = 0; i < guardedDst.size(); ++i) {
            ASSERT_EQ(guardedDst[i], kCanary) << "Output buffer modified at byte " << i;
        }
    };

    // Non-ASTC encode enum values.
    for (const ImageEncode badEncode : {ImageEncode::NONE, ImageEncode::BC7, ImageEncode::END, static_cast<ImageEncode>(77u)}) {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.encode               = badEncode;
        req.dstSize              = 256u;
        expectRejected(req, dst, "non-ASTC encode");
    }

    // Invalid ASTC block sizes outside {4, 6, 8}.
    for (const uint32_t badBlock : {0u, 1u, 2u, 3u, 5u, 7u, 10u, 12u, 16u}) {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, badBlock, dst);
        req.dstSize              = 256u;
        expectRejected(req, dst, "invalid blockSize");
    }

    // Invalid Quality enum bounds.
    for (const Quality badQuality : {Quality::END, static_cast<Quality>(99u)}) {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.quality              = badQuality;
        req.dstSize              = 256u;
        expectRejected(req, dst, "invalid quality");
    }

    // Null source / destination pointers.
    {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.srcPixels            = nullptr;
        req.dstSize              = 256u;
        expectRejected(req, dst, "null srcPixels");
    }
    {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.dstBlocks            = nullptr;
        req.dstSize              = 256u;
        expectRejected(req, dst, "null dstBlocks");
    }
    {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.srcPixels            = nullptr;
        req.dstBlocks            = nullptr;
        req.dstSize              = 256u;
        expectRejected(req, dst, "null src and dst");
    }

    // Zero dimensions.
    for (const auto [w, h] : std::array<std::pair<uint32_t, uint32_t>, 3>{{{0u, 4u}, {4u, 0u}, {0u, 0u}}}) {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.width                = w;
        req.height               = h;
        req.srcStride            = w * 4u;
        req.dstSize              = 64u;
        expectRejected(req, dst, "zero dimension");
    }

    // Non-multiple-of-blockSize dimensions for 4, 6, and 8.
    struct BadDimCase {
        uint32_t blockSize;
        uint32_t w;
        uint32_t h;
    };
    const std::array<BadDimCase, 9> badDims = {{
        {4u, 6u, 4u},
        {4u, 4u, 6u},
        {4u, 5u, 5u},
        {6u, 8u, 6u},
        {6u, 6u, 8u},
        {6u, 4u, 4u},
        {8u, 12u, 8u},
        {8u, 8u, 12u},
        {8u, 6u, 6u},
    }};
    for (const auto &tc : badDims) {
        const auto           src = MakeSolidRgba(tc.w, tc.h, 60u, 70u, 80u, 255u);
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src, tc.w, tc.h, tc.blockSize, dst);
        req.dstSize              = 256u;
        expectRejected(req, dst, "non-multiple-of-blockSize dimension");
    }

    // srcStride < width * 4.
    for (const uint32_t badStride : {0u, 16u, 31u}) {
        const auto           src8x8 = MakeGradientRgba(8u, 8u);
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src8x8, 8u, 8u, 4u, dst);
        req.srcStride            = badStride;
        req.dstSize              = 64u;
        expectRejected(req, dst, "srcStride < width * 4");
    }

    // Undersized dstSize for block sizes 4, 6, and 8.
    {
        std::vector<uint8_t> dst(256u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 4u, dst);
        req.dstSize              = 0u;
        expectRejected(req, dst, "dstSize == 0 for 16x16 block 4");
        req.dstSize = 255u;
        expectRejected(req, dst, "dstSize == 255 for 16x16 block 4");
    }
    {
        const auto           src18x12 = MakeGradientRgba(18u, 12u);
        std::vector<uint8_t> dst(96u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src18x12, 18u, 12u, 6u, dst);
        req.dstSize              = 95u;
        expectRejected(req, dst, "dstSize == 95 for 18x12 block 6");
    }
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 8u, dst);
        req.dstSize              = 63u;
        expectRejected(req, dst, "dstSize == 63 for 16x16 block 8");
    }

    // Oversized dstSize must succeed and leave trailing canary bytes untouched.
    {
        std::vector<uint8_t> dst(64u + 32u, kCanary);
        auto                 req = MakeValidAstcRequest(src16x16, 16u, 16u, 8u, dst);
        req.dstSize              = static_cast<uint32_t>(dst.size());
        std::string error;
        ASSERT_TRUE(encoder->Encode(req, error)) << error;
        for (size_t i = 64u; i < dst.size(); ++i) {
            ASSERT_EQ(dst[i], kCanary) << "Trailing canary overwritten at byte " << i;
        }
    }
}

TEST(TexCompAstcEncoderTest, ValidEncodingAcrossBlockSizesQualityTiersAndProfiles)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    struct BlockLayout {
        uint32_t blockSize;
        uint32_t width;
        uint32_t height;
        uint32_t expectedBytes;
    };

    const std::array<BlockLayout, 3> layouts = {{
        {4u, 16u, 16u, 256u},
        {6u, 18u, 12u, 96u},
        {8u, 16u, 16u, 64u},
    }};

    const std::array<Quality, 5> tiers = {
        Quality::ULTRA_FAST, Quality::VERY_FAST, Quality::FAST, Quality::BASIC, Quality::SLOW,
    };

    constexpr uint8_t kCanary = 0xA5u;

    for (const auto &layout : layouts) {
        const auto opaqueSrc = MakeGradientRgba(layout.width, layout.height, 1u, false);
        const auto alphaSrc  = MakeGradientRgba(layout.width, layout.height, 2u, true);

        for (const Quality quality : tiers) {
            for (const bool srgb : {false, true}) {
                for (const bool hasAlpha : {false, true}) {
                    SCOPED_TRACE("block=" + std::to_string(layout.blockSize) + " quality=" + std::to_string(static_cast<uint32_t>(quality)) +
                                 " srgb=" + (srgb ? "1" : "0") + " alpha=" + (hasAlpha ? "1" : "0"));

                    const auto          &src = hasAlpha ? alphaSrc : opaqueSrc;
                    std::vector<uint8_t> dst(layout.expectedBytes + 16u, kCanary);
                    auto                 req = MakeValidAstcRequest(src, layout.width, layout.height, layout.blockSize, dst, quality, srgb, hasAlpha);
                    req.dstSize              = layout.expectedBytes;

                    std::string error;
                    ASSERT_TRUE(encoder->Encode(req, error)) << error;
                    EXPECT_FALSE(IsAllByte(dst.data(), layout.expectedBytes, 0u));
                    EXPECT_FALSE(IsAllByte(dst.data(), layout.expectedBytes, kCanary));

                    for (uint32_t off = 0u; off < layout.expectedBytes; off += 16u) {
                        EXPECT_FALSE(IsAllByte(dst.data() + off, 16u, kCanary)) << "Block not written at offset " << off;
                    }
                    for (size_t i = layout.expectedBytes; i < dst.size(); ++i) {
                        ASSERT_EQ(dst[i], kCanary) << "Trailing canary modified at byte " << i;
                    }
                }
            }
        }
    }
}

TEST(TexCompAstcEncoderTest, DistinctInputsProduceDistinctOutputsAndDeterminismHolds)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    struct BlockLayout {
        uint32_t blockSize;
        uint32_t width;
        uint32_t height;
        uint32_t expectedBytes;
    };

    const std::array<BlockLayout, 3> layouts = {{
        {4u, 16u, 16u, 256u},
        {6u, 18u, 12u, 96u},
        {8u, 16u, 16u, 64u},
    }};

    for (const auto &layout : layouts) {
        SCOPED_TRACE("block=" + std::to_string(layout.blockSize));

        const auto red   = MakeSolidRgba(layout.width, layout.height, 240u, 20u, 20u, 255u);
        const auto blue  = MakeSolidRgba(layout.width, layout.height, 20u, 20u, 240u, 255u);
        const auto opq   = MakeSolidRgba(layout.width, layout.height, 120u, 160u, 200u, 255u);
        const auto trans = MakeSolidRgba(layout.width, layout.height, 120u, 160u, 200u, 64u);
        const auto gradA = MakeGradientRgba(layout.width, layout.height, 1u, true);
        const auto gradB = MakeGradientRgba(layout.width, layout.height, 7u, true);

        auto encodeTo = [&](const std::vector<uint8_t> &src, Quality quality, bool srgb, bool hasAlpha) {
            std::vector<uint8_t> out(layout.expectedBytes, 0x5Au);
            const auto           req = MakeValidAstcRequest(src, layout.width, layout.height, layout.blockSize, out, quality, srgb, hasAlpha);
            std::string          error;
            EXPECT_TRUE(encoder->Encode(req, error)) << error;
            return out;
        };

        EXPECT_NE(encodeTo(red, Quality::FAST, true, false), encodeTo(blue, Quality::FAST, true, false));
        EXPECT_NE(encodeTo(opq, Quality::FAST, false, true), encodeTo(trans, Quality::FAST, false, true));
        EXPECT_NE(encodeTo(gradA, Quality::FAST, true, true), encodeTo(gradB, Quality::FAST, true, true));

        // Repeated calls with identical parameters must be bit-exact.
        for (const Quality quality : {Quality::ULTRA_FAST, Quality::FAST, Quality::SLOW}) {
            const auto run1 = encodeTo(gradA, quality, true, true);
            const auto run2 = encodeTo(gradA, quality, true, true);
            const auto run3 = encodeTo(gradA, quality, true, true);
            EXPECT_EQ(run2, run1);
            EXPECT_EQ(run3, run1);
        }
    }
}

TEST(TexCompAstcEncoderTest, NonTightSrcStrideProducesBitIdenticalOutput)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    struct StrideCase {
        uint32_t blockSize;
        uint32_t width;
        uint32_t height;
    };

    const std::array<StrideCase, 3> cases = {{
        {4u, 16u, 12u},
        {6u, 12u, 12u},
        {8u, 16u, 8u},
    }};

    for (const auto &tc : cases) {
        const uint32_t rowBytes = tc.width * 4u;
        const uint32_t dstBytes = (tc.width / tc.blockSize) * (tc.height / tc.blockSize) * 16u;
        const auto     tightSrc = MakeGradientRgba(tc.width, tc.height, tc.blockSize, true);

        std::vector<uint8_t> tightOut(dstBytes, 0u);
        {
            const auto  req = MakeValidAstcRequest(tightSrc, tc.width, tc.height, tc.blockSize, tightOut, Quality::FAST, true, true);
            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;
        }

        for (const uint32_t extraStrideBytes : {24u, 5u}) {
            const uint32_t       paddedStride = rowBytes + extraStrideBytes;
            std::vector<uint8_t> paddedSrc(static_cast<size_t>(paddedStride) * static_cast<size_t>(tc.height), 0u);
            for (uint32_t y = 0; y < tc.height; ++y) {
                std::memcpy(paddedSrc.data() + static_cast<size_t>(y) * paddedStride, tightSrc.data() + static_cast<size_t>(y) * rowBytes, rowBytes);
                for (uint32_t p = 0; p < extraStrideBytes; ++p) {
                    paddedSrc[static_cast<size_t>(y) * paddedStride + rowBytes + p] = static_cast<uint8_t>((0xC3u + y * 11u + p * 19u) & 0xFFu);
                }
            }

            std::vector<uint8_t> paddedOut(dstBytes, 0u);
            auto                 req = MakeValidAstcRequest(paddedSrc, tc.width, tc.height, tc.blockSize, paddedOut, Quality::FAST, true, true);
            req.srcStride            = paddedStride;

            std::string error;
            ASSERT_TRUE(encoder->Encode(req, error)) << error;
            EXPECT_EQ(paddedOut, tightOut) << "block=" << tc.blockSize << " extraStride=" << extraStrideBytes;
        }
    }
}

TEST(TexCompAstcEncoderTest, ConcurrentMultiThreadedEncodingMatchesSingleThreadedBaseline)
{
    const auto encoder = sky::texcomp::CreateAstcBlockEncoder();
    ASSERT_NE(encoder, nullptr);

    struct Workload {
        uint32_t             blockSize;
        uint32_t             width;
        uint32_t             height;
        uint32_t             extraStride;
        Quality              quality;
        bool                 srgb;
        bool                 hasAlpha;
        std::vector<uint8_t> srcBuffer;
        uint32_t             srcStride;
        uint32_t             dstBytes;
        std::vector<uint8_t> baseline;
    };

    auto buildWorkload = [&](uint32_t blockSize, uint32_t width, uint32_t height, uint32_t extraStride, Quality quality, bool srgb, bool hasAlpha,
                             uint32_t seed) {
        Workload w;
        w.blockSize   = blockSize;
        w.width       = width;
        w.height      = height;
        w.extraStride = extraStride;
        w.quality     = quality;
        w.srgb        = srgb;
        w.hasAlpha    = hasAlpha;
        w.srcStride   = width * 4u + extraStride;
        w.dstBytes    = (width / blockSize) * (height / blockSize) * 16u;

        const auto tight = MakeGradientRgba(width, height, seed, hasAlpha);
        w.srcBuffer.assign(static_cast<size_t>(w.srcStride) * static_cast<size_t>(height), 0x7Eu);
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(w.srcBuffer.data() + static_cast<size_t>(y) * w.srcStride, tight.data() + static_cast<size_t>(y) * (width * 4u), width * 4u);
        }

        w.baseline.assign(w.dstBytes, 0u);
        auto req      = MakeValidAstcRequest(w.srcBuffer, w.width, w.height, w.blockSize, w.baseline, w.quality, w.srgb, w.hasAlpha);
        req.srcStride = w.srcStride;
        std::string error;
        EXPECT_TRUE(encoder->Encode(req, error)) << error;
        return w;
    };

    std::vector<Workload> workloads;
    workloads.push_back(buildWorkload(4u, 16u, 16u, 0u, Quality::ULTRA_FAST, true, false, 1u));
    workloads.push_back(buildWorkload(6u, 18u, 12u, 24u, Quality::VERY_FAST, false, true, 2u));
    workloads.push_back(buildWorkload(8u, 16u, 16u, 0u, Quality::FAST, true, true, 3u));
    workloads.push_back(buildWorkload(4u, 12u, 16u, 12u, Quality::BASIC, false, false, 4u));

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
                std::vector<uint8_t> out(w.dstBytes, 0u);
                auto                 req = MakeValidAstcRequest(w.srcBuffer, w.width, w.height, w.blockSize, out, w.quality, w.srgb, w.hasAlpha);
                req.srcStride            = w.srcStride;
                std::string error;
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
}

TEST(TexCompAstcEncoderTest, EndToEndRegistryAndImageCompressorForAllBlockSizes)
{
    auto *registry = ImageBlockEncoderRegistry::Get();
    ASSERT_NE(registry, nullptr);

    struct CompressorCase {
        uint32_t    srcW;
        uint32_t    srcH;
        uint32_t    block;
        bool        srgb;
        PixelFormat expectedFormat;
        uint32_t    expectedBytes;
    };

    const std::array<CompressorCase, 3> cases = {{
        {9u, 9u, 4u, true, PixelFormat::ASTC_4x4_SRGB_BLOCK, 144u},
        {7u, 7u, 6u, false, PixelFormat::ASTC_6x6_UNORM_BLOCK, 64u},
        {9u, 9u, 8u, true, PixelFormat::ASTC_8x8_SRGB_BLOCK, 64u},
    }};

    {
        ScopedEncoderRegistration guard(ImageEncode::ASTC, sky::texcomp::CreateAstcBlockEncoder());
        ASSERT_TRUE(guard.IsRegistered());
        EXPECT_TRUE(registry->HasEncoder(ImageEncode::ASTC));

        for (const auto &tc : cases) {
            SCOPED_TRACE(std::to_string(tc.srcW) + "x" + std::to_string(tc.srcH) + " block=" + std::to_string(tc.block));

            const auto srcPx = MakeGradientRgba(tc.srcW, tc.srcH, tc.block, false);
            auto       image = ImageObject::CreateImage2D(tc.srcW, tc.srcH, PixelFormat::RGBA8_UNORM);
            image->FillMip0(srcPx.data(), static_cast<uint32_t>(srcPx.size()));

            ImageBuildConfig config;
            config.encode  = ImageEncode::ASTC;
            config.block   = tc.block;
            config.quality = Quality::FAST;
            config.srgb    = tc.srgb;

            ASSERT_EQ(ResolveImageFormat(config), tc.expectedFormat);

            auto runCompress = [&]() {
                auto                     compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
                ImageCompressor::Payload payload;
                payload.image      = image;
                payload.compressed = compressed;
                payload.config     = config;
                payload.mip        = 0u;
                payload.hasAlpha   = false;

                ImageCompressor compressor(payload);
                compressor.DoWork();
                EXPECT_TRUE(compressor.HasSucceeded()) << compressor.GetError();
                return compressed;
            };

            const auto first  = runCompress();
            const auto second = runCompress();

            ASSERT_NE(first->mips[0].data, nullptr);
            ASSERT_EQ(first->mips[0].dataLength, tc.expectedBytes);
            EXPECT_FALSE(IsAllByte(first->mips[0].data.get(), tc.expectedBytes, 0u));

            ASSERT_NE(second->mips[0].data, nullptr);
            ASSERT_EQ(second->mips[0].dataLength, tc.expectedBytes);
            EXPECT_EQ(std::memcmp(first->mips[0].data.get(), second->mips[0].data.get(), tc.expectedBytes), 0);
        }
    }

    EXPECT_FALSE(registry->HasEncoder(ImageEncode::ASTC));

    // After unregistration, ImageCompressor must fail closed.
    const auto srcPx = MakeGradientRgba(8u, 8u);
    auto       image = ImageObject::CreateImage2D(8u, 8u, PixelFormat::RGBA8_UNORM);
    image->FillMip0(srcPx.data(), static_cast<uint32_t>(srcPx.size()));
    ImageBuildConfig config;
    config.encode                       = ImageEncode::ASTC;
    config.block                        = 4u;
    auto                     compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
    ImageCompressor::Payload payload;
    payload.image      = image;
    payload.compressed = compressed;
    payload.config     = config;
    payload.mip        = 0u;
    ImageCompressor compressor(payload);
    compressor.DoWork();
    EXPECT_FALSE(compressor.HasSucceeded());
    EXPECT_FALSE(compressor.GetError().empty());
    EXPECT_EQ(compressed->mips[0].data, nullptr);
    EXPECT_EQ(compressed->mips[0].dataLength, 0u);
    EXPECT_EQ(compressed->mips[0].rowPitch, 0u);
}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
