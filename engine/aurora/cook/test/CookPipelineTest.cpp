//
// Cook pipeline tests: KTX parsing, block compression sizing, ImageAssetData
// output mapping and build-preset bundle resolution.
//

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/cook/image/AuroraImageBuilder.h>
#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageAssetWriter.h>
#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageCompressor.h>
#include <aurora/cook/image/ImageCookSettings.h>
#include <aurora/cook/image/ImageSource.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/CookConfig.h>
#include <framework/serialization/SerializationContext.h>

#include <core/archive/MemoryStreamArchive.h>
#include <core/file/FileSystem.h>
#include <framework/serialization/JsonArchive.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace sky;
using namespace sky::aurora;
using namespace sky::aurora::cook;

namespace {

    void Put32(std::vector<uint8_t> &bytes, size_t offset, uint32_t value)
    {
        std::memcpy(bytes.data() + offset, &value, 4);
    }

    void Put64(std::vector<uint8_t> &bytes, size_t offset, uint64_t value)
    {
        std::memcpy(bytes.data() + offset, &value, 8);
    }

    const uint8_t KTX1_ID[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    const uint8_t KTX2_ID[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};

    std::vector<uint8_t> MakeKtx1()
    {
        std::vector<uint8_t> bytes(64 + 4 + 16, 0);
        std::memcpy(bytes.data(), KTX1_ID, 12);
        Put32(bytes, 12, 0x04030201);
        Put32(bytes, 16, 0x1401); // GL_UNSIGNED_BYTE
        Put32(bytes, 20, 1);
        Put32(bytes, 24, 0x1908); // GL_RGBA
        Put32(bytes, 28, 0x8058); // GL_RGBA8
        Put32(bytes, 32, 0x1908);
        Put32(bytes, 36, 2);
        Put32(bytes, 40, 2);
        Put32(bytes, 52, 1); // faces
        Put32(bytes, 56, 1); // mips
        Put32(bytes, 64, 16);
        for (uint32_t i = 0; i < 16; ++i) {
            bytes[68 + i] = static_cast<uint8_t>(i * 10);
        }
        return bytes;
    }

    std::vector<uint8_t> MakeKtx2(uint32_t superCompression)
    {
        std::vector<uint8_t> bytes(80 + 24 + 16, 0);
        std::memcpy(bytes.data(), KTX2_ID, 12);
        Put32(bytes, 12, 37); // VK_FORMAT_R8G8B8A8_UNORM
        Put32(bytes, 16, 1);
        Put32(bytes, 20, 2);
        Put32(bytes, 24, 2);
        Put32(bytes, 28, 1);
        Put32(bytes, 32, 1); // layerCount
        Put32(bytes, 36, 1); // faceCount
        Put32(bytes, 40, 1); // levelCount
        Put32(bytes, 44, superCompression);

        Put64(bytes, 80, 104); // level 0 byteOffset
        Put64(bytes, 88, 16);  // level 0 byteLength
        for (uint32_t i = 0; i < 16; ++i) {
            bytes[104 + i] = static_cast<uint8_t>(i);
        }
        return bytes;
    }

    std::vector<uint8_t> FullMipPixels(uint32_t level)
    {
        const uint32_t       width  = std::max(1u, 256u >> level);
        const uint32_t       height = std::max(1u, 128u >> level);
        std::vector<uint8_t> pixels(width * height * 4);
        for (size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = static_cast<uint8_t>((level * 31 + i * 13) % 251 + 1);
        return pixels;
    }

    std::vector<uint8_t> MakeFullMipKtx1()
    {
        auto bytes = MakeKtx1();
        bytes.resize(64);
        Put32(bytes, 36, 256);
        Put32(bytes, 40, 128);
        Put32(bytes, 56, 9);
        for (uint32_t level = 0; level < 9; ++level) {
            const auto pixels = FullMipPixels(level);
            const auto offset = bytes.size();
            bytes.resize(offset + 4 + pixels.size());
            Put32(bytes, offset, static_cast<uint32_t>(pixels.size()));
            std::copy(pixels.begin(), pixels.end(), bytes.begin() + offset + 4);
        }
        return bytes;
    }

    std::vector<uint8_t> MakeFullMipKtx2()
    {
        constexpr uint32_t dfdOffset = 80 + 9 * 24;
        constexpr uint32_t dfdSize   = 92;
        auto               bytes     = MakeKtx2(0);
        bytes.resize(dfdOffset + dfdSize, 0);
        Put32(bytes, 20, 256);
        Put32(bytes, 24, 128);
        Put32(bytes, 28, 0);
        Put32(bytes, 32, 0);
        Put32(bytes, 40, 9);
        Put32(bytes, 48, dfdOffset);
        Put32(bytes, 52, dfdSize);
        std::fill(bytes.begin() + 80, bytes.end(), 0);
        Put32(bytes, dfdOffset, dfdSize);
        Put32(bytes, dfdOffset + 8, (88u << 16) | 2u);
        bytes[dfdOffset + 12] = 1;
        bytes[dfdOffset + 13] = 1;
        bytes[dfdOffset + 14] = 1;
        bytes[dfdOffset + 20] = 4;
        for (uint32_t channel = 0; channel < 4; ++channel) {
            const auto offset = dfdOffset + 28 + channel * 16;
            Put32(bytes, offset, channel * 8 | (7u << 16) | ((channel == 3 ? 15u : channel) << 24));
            Put32(bytes, offset + 12, 255);
        }
        // KTX2 stores the smallest mip first; the level index supplies logical order.
        for (uint32_t reverse = 0; reverse < 9; ++reverse) {
            const auto level  = 8 - reverse;
            const auto pixels = FullMipPixels(level);
            const auto offset = bytes.size();
            Put64(bytes, 80 + level * 24, offset);
            Put64(bytes, 88 + level * 24, pixels.size());
            Put64(bytes, 96 + level * 24, pixels.size());
            bytes.insert(bytes.end(), pixels.begin(), pixels.end());
        }
        return bytes;
    }

    void VerifyFullMipEnvironment(const std::vector<uint8_t> &bytes)
    {
        CookImageSource source;
        ASSERT_TRUE(LoadKtx(bytes, source));
        ASSERT_FALSE(source.precompressed);
        ASSERT_NE(source.image, nullptr);
        ASSERT_EQ(source.image->mips.size(), 9u);
        EXPECT_EQ(source.assetType, ImageAssetType::TEXTURE_2D);
        std::vector<uint8_t> expected;
        for (uint32_t level = 0; level < 9; ++level) {
            SCOPED_TRACE(level);
            const auto  pixels = FullMipPixels(level);
            const auto &mip    = source.image->mips[level];
            ASSERT_EQ(mip.width, std::max(1u, 256u >> level));
            ASSERT_EQ(mip.height, std::max(1u, 128u >> level));
            ASSERT_EQ(mip.dataLength, pixels.size());
            ASSERT_NE(mip.data, nullptr);
            EXPECT_TRUE(std::equal(pixels.begin(), pixels.end(), mip.data.get()));
            expected.insert(expected.end(), pixels.begin(), pixels.end());
        }
        ImageAssetData data;
        WriteImageAsset(*source.image, source.assetType, data);
        ASSERT_EQ(data.slices.size(), 9u);
        EXPECT_EQ(data.format, PixelFormat::RGBA8_UNORM);
        EXPECT_EQ(data.width, 256u);
        EXPECT_EQ(data.height, 128u);
        EXPECT_EQ(data.mipLevels, 9u);
        EXPECT_EQ(data.arrayLayers, 1u);
        uint32_t offset = 0;
        for (uint32_t level = 0; level < 9; ++level) {
            SCOPED_TRACE(level);
            const auto  pixels = FullMipPixels(level);
            const auto &slice  = data.slices[level];
            EXPECT_EQ(slice.offset, offset);
            EXPECT_EQ(slice.size, pixels.size());
            EXPECT_EQ(slice.mipLevel, level);
            EXPECT_EQ(slice.layer, 0u);
            EXPECT_EQ(slice.depth, 0u);
            offset += static_cast<uint32_t>(pixels.size());
        }
        EXPECT_EQ(data.slices.back().offset, 174760u);
        EXPECT_EQ(data.slices.back().size, 4u);
        ASSERT_EQ(data.rawData.size(), 174764u);
        EXPECT_EQ(data.rawData, expected);
    }

    ImageObjectPtr MakeRGBA8(uint32_t width, uint32_t height, uint32_t depth = 1)
    {
        auto image   = ImageObject::CreateImage2D(width, height, PixelFormat::RGBA8_UNORM);
        image->depth = depth;
        image->FillMip0();
        for (uint32_t i = 0; i < width * height * depth; ++i) {
            image->mips[0].data[i * 4 + 0] = 10;
            image->mips[0].data[i * 4 + 1] = 20;
            image->mips[0].data[i * 4 + 2] = 30;
            image->mips[0].data[i * 4 + 3] = 255;
        }
        return image;
    }

    class StubBlockEncoder : public IImageBlockEncoder {
    public:
        explicit StubBlockEncoder(ImageEncode supported) : encode(supported)
        {
        }

        std::string_view GetEncoderId() const override
        {
            return "stub_encoder";
        }

        uint32_t GetEncoderVersion() const override
        {
            return 1u;
        }

        bool Supports(ImageEncode target) const override
        {
            return target == encode;
        }

        bool Encode(const ImageBlockEncodeRequest &request, std::string &error) const override
        {
            if (request.encode != encode || request.dstBlocks == nullptr || request.dstSize == 0) {
                error = "invalid stub encode request";
                return false;
            }
            std::memset(request.dstBlocks, 0xA5, request.dstSize);
            return true;
        }

    private:
        ImageEncode encode = ImageEncode::NONE;
    };

    struct ScopedStubEncoder {
        ImageEncode                         encode;
        std::shared_ptr<IImageBlockEncoder> encoder;

        explicit ScopedStubEncoder(ImageEncode target) : encode(target), encoder(std::make_shared<StubBlockEncoder>(target))
        {
            EXPECT_TRUE(ImageBlockEncoderRegistry::Get()->Register(encode, encoder));
        }

        ~ScopedStubEncoder()
        {
            EXPECT_TRUE(ImageBlockEncoderRegistry::Get()->Unregister(encode, encoder));
        }
    };

    uint32_t CompressOne(const PixelFormat format, const ImageBuildConfig &config, uint32_t width, uint32_t height)
    {
        const ScopedStubEncoder stub(config.encode);
        auto                    image      = MakeRGBA8(width, height);
        auto                    compressed = CompressedImage::CreateFromImageObject(image, format);

        ImageCompressor::Payload payload;
        payload.image      = image;
        payload.compressed = compressed;
        payload.config     = config;
        payload.mip        = 0;
        payload.hasAlpha   = false;
        ImageCompressor worker(payload);
        worker.DoWork();
        EXPECT_TRUE(worker.HasSucceeded()) << worker.GetError();

        EXPECT_EQ(compressed->format, format);
        return compressed->mips[0].dataLength;
    }

} // namespace

TEST(CookSourceTest, ParseKtx1)
{
    CookImageSource source;
    ASSERT_TRUE(LoadKtx(MakeKtx1(), source));
    ASSERT_NE(source.image, nullptr);
    EXPECT_EQ(source.image->format, PixelFormat::RGBA8_UNORM);
    EXPECT_EQ(source.image->width, 2u);
    EXPECT_EQ(source.image->mips[0].data[0], 0u);
    EXPECT_EQ(source.image->mips[0].data[1], 10u);
    EXPECT_EQ(source.image->mips[0].data[4], 40u);
}

TEST(CookSourceTest, ParseKtx2)
{
    CookImageSource source;
    ASSERT_TRUE(LoadKtx(MakeKtx2(0), source));
    ASSERT_NE(source.image, nullptr);
    EXPECT_EQ(source.image->format, PixelFormat::RGBA8_UNORM);
    EXPECT_EQ(source.image->width, 2u);
}

TEST(CookSourceTest, Ktx1NonSquareFullMipChainPreservesEnvironmentBytes)
{
    VerifyFullMipEnvironment(MakeFullMipKtx1());
}

TEST(CookSourceTest, Ktx2NonSquareFullMipChainPreservesEnvironmentBytes)
{
    VerifyFullMipEnvironment(MakeFullMipKtx2());
}

TEST(CookSourceTest, RejectSupercompressedKtx2)
{
    CookImageSource source;
    EXPECT_FALSE(LoadKtx(MakeKtx2(1), source));
}

TEST(CookCompressTest, Bc7BlockAlignedSize)
{
    ImageBuildConfig config;
    config.encode = ImageEncode::BC7;
    config.srgb   = true;

    // 8x8 BC7 = (8/4)*(8/4) blocks * 16 bytes = 64.
    EXPECT_EQ(CompressOne(ResolveImageFormat(config), config, 8, 8), 64u);
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::BC7_SRGB_BLOCK);
}

TEST(CookCompressTest, AstcBlockAlignedSize)
{
    ImageBuildConfig config;
    config.encode = ImageEncode::ASTC;
    config.block  = 4;
    config.srgb   = true;

    // 9x9 ASTC 4x4 -> ceil(9/4)^2 = 9 blocks * 16 bytes = 144.
    EXPECT_EQ(CompressOne(ResolveImageFormat(config), config, 9, 9), 144u);
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_4x4_SRGB_BLOCK);
}

TEST(CookCompressTest, Astc8x8Format)
{
    ImageBuildConfig config;
    config.encode = ImageEncode::ASTC;
    config.block  = 8;
    config.srgb   = false;

    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_8x8_UNORM_BLOCK);
    // 8x8 -> 1 block * 16 bytes.
    EXPECT_EQ(CompressOne(ResolveImageFormat(config), config, 8, 8), 16u);
}

TEST(CookAssetWriterTest, Write2D)
{
    auto           image = MakeRGBA8(2, 2);
    ImageAssetData data;
    WriteImageAsset(*image, ImageAssetType::TEXTURE_2D, data);

    EXPECT_EQ(data.type, ImageAssetType::TEXTURE_2D);
    EXPECT_EQ(data.format, PixelFormat::RGBA8_UNORM);
    EXPECT_EQ(data.mipLevels, 1u);
    EXPECT_EQ(data.arrayLayers, 1u);
    ASSERT_EQ(data.slices.size(), 1u);
    EXPECT_EQ(data.slices[0].size, 16u);
    EXPECT_EQ(data.rawData.size(), 16u);
}

TEST(CookAssetWriterTest, WriteCube)
{
    auto           image = MakeRGBA8(2, 2, 6);
    ImageAssetData data;
    WriteImageAsset(*image, ImageAssetType::TEXTURE_CUBE, data);

    EXPECT_EQ(data.type, ImageAssetType::TEXTURE_CUBE);
    EXPECT_EQ(data.arrayLayers, 6u);
    ASSERT_EQ(data.slices.size(), 6u);
    EXPECT_EQ(data.slices[5].layer, 5u);
    EXPECT_EQ(data.rawData.size(), 6u * 16u);
}

TEST(CookAssetWriterTest, WriteCompressed)
{
    const ScopedStubEncoder stub(ImageEncode::BC7);
    ImageBuildConfig        config;
    config.encode = ImageEncode::BC7;
    config.srgb   = false;

    auto                     image      = MakeRGBA8(8, 8);
    auto                     compressed = CompressedImage::CreateFromImageObject(image, ResolveImageFormat(config));
    ImageCompressor::Payload payload;
    payload.image      = image;
    payload.compressed = compressed;
    payload.config     = config;
    payload.mip        = 0;
    ImageCompressor worker(payload);
    worker.DoWork();
    ASSERT_TRUE(worker.HasSucceeded()) << worker.GetError();

    ImageAssetData data;
    WriteImageAsset(*compressed, ImageAssetType::TEXTURE_2D, data);
    EXPECT_EQ(data.format, PixelFormat::BC7_UNORM_BLOCK);
    ASSERT_EQ(data.slices.size(), 1u);
    EXPECT_EQ(data.slices[0].size, 64u);
}

TEST(CookConfigTest, LoadCookTargetsAndResolveInheritedImageSettings)
{
    CookConfig  cookCfg;
    std::string err;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "base": { "abstract": true, "image": { "encode": "NONE", "srgb": true, "maxSize": 2048, "generateMip": true } },
        "windows": { "extends": "base", "image": { "encode": "BC7" } },
        "android": { "extends": "base", "image": { "encode": "ASTC", "block": 8, "maxSize": 1024 } }
      }
    })",
                              &err))
        << err;

    AuroraImageBuilder builder;
    Any                resolved;
    ASSERT_TRUE(builder.ResolveSettings(cookCfg, "android", {}, resolved, err)) << err;
    const auto *cfg = resolved.GetAsConst<ImageCookSettings>();
    ASSERT_NE(cfg, nullptr);
    EXPECT_EQ(cfg->encode, ImageEncode::ASTC);
    EXPECT_EQ(cfg->block, 8u);
    EXPECT_EQ(cfg->maxSize, 1024u);
    EXPECT_TRUE(cfg->srgb);
    EXPECT_TRUE(cfg->generateMip);
    EXPECT_EQ(ResolveImageFormat(*cfg), PixelFormat::ASTC_8x8_SRGB_BLOCK);

    Any winResolved;
    ASSERT_TRUE(builder.ResolveSettings(cookCfg, "windows", {}, winResolved, err)) << err;
    const auto *winCfg = winResolved.GetAsConst<ImageCookSettings>();
    ASSERT_NE(winCfg, nullptr);
    EXPECT_EQ(winCfg->encode, ImageEncode::BC7);
    EXPECT_EQ(winCfg->maxSize, 2048u);
}

TEST(CookConfigTest, AuroraImageBuilderDescribeSettings)
{
    CookConfig cookCfg;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "windows": { "image": { "encode": "BC7", "srgb": true, "maxSize": 2048, "generateMip": true } }
      }
    })"));

    AuroraImageBuilder builder;
    const auto         settings = builder.DescribeSettings(cookCfg, "windows", {});
    ASSERT_FALSE(settings.empty());
    const auto find = [&settings](const std::string &key) {
        for (const auto &[k, v] : settings) {
            if (k == key) {
                return v;
            }
        }
        return std::string{};
    };
    EXPECT_EQ(find("encode"), "BC7");
    EXPECT_EQ(find("srgb"), "true");
    EXPECT_EQ(find("maxSize"), "2048");
    EXPECT_EQ(find("generateMip"), "true");
    EXPECT_EQ(find("block"), "4");
}

TEST(CookConfigTest, ImageCookSettingsRejectsUnknownKeysAndInvalidBlock)
{
    CookConfig cookCfg;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "android": { "image": { "encode": "ASTC", "block": 4, "maxSize": 1024, "generateMip": true } }
      }
    })"));

    AuroraImageBuilder builder;
    std::string        err;
    const Any          resolved = builder.MakeSettings(cookCfg, "android", {{"maxSize", "512"}, {"generateMip", "false"}, {"block", "8"}}, &err);
    const auto        *cfg      = resolved.GetAsConst<ImageCookSettings>();
    ASSERT_NE(cfg, nullptr) << err;
    EXPECT_EQ(cfg->maxSize, 512u);
    EXPECT_FALSE(cfg->generateMip);
    EXPECT_EQ(cfg->block, 8u);
    EXPECT_EQ(cfg->encode, ImageEncode::ASTC);

    EXPECT_EQ(builder.MakeSettings(cookCfg, "android", {{"unknownKey", "x"}}, &err).Data(), nullptr);
    EXPECT_EQ(builder.MakeSettings(cookCfg, "android", {{"block", "5"}}, &err).Data(), nullptr);
}

TEST(CookConfigTest, AstcBlockResolveFormat)
{
    ImageBuildConfig config;
    config.encode = ImageEncode::ASTC;
    config.srgb   = false;

    config.block = 4;
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_4x4_UNORM_BLOCK);
    config.block = 6;
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_6x6_UNORM_BLOCK);
    config.block = 8;
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_8x8_UNORM_BLOCK);

    config.srgb  = true;
    config.block = 6;
    EXPECT_EQ(ResolveImageFormat(config), PixelFormat::ASTC_6x6_SRGB_BLOCK);
}

TEST(CookConfigTest, ImageBuilderReflectedSettings)
{
    CookConfig cookCfg;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "android": { "image": { "encode": "ASTC", "block": 4, "srgb": true, "quality": "FAST", "maxSize": 1024, "generateMip": true } }
      }
    })"));

    AuroraImageBuilder builder;
    ASSERT_NE(builder.GetSettingsType(), nullptr);

    const auto preset = builder.MakeBaselineSettings(cookCfg, "android");
    ASSERT_NE(preset.Data(), nullptr);
    const auto *values = preset.GetAsConst<ImageCookSettings>();
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(values->encode, ImageEncode::ASTC);
    EXPECT_EQ(values->maxSize, 1024u);

    // No difference from the target baseline -> empty sparse override.
    EXPECT_TRUE(builder.DiffSettings(cookCfg, "android", preset).empty());

    // A changed field yields only that key.
    auto edited        = *values;
    edited.maxSize     = 512;
    edited.generateMip = false;
    const auto diff    = builder.DiffSettings(cookCfg, "android", Any(edited));
    EXPECT_EQ(diff.at("maxSize"), "512");
    EXPECT_EQ(diff.at("generateMip"), "false");
    EXPECT_EQ(diff.size(), 2u);
}

TEST(CookConfigTest, AuroraImageBuilderDescribeSettingsOverride)
{
    CookConfig cookCfg;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "android": { "image": { "encode": "ASTC", "block": 4, "srgb": true, "quality": "FAST", "maxSize": 1024, "generateMip": true } }
      }
    })"));

    AuroraImageBuilder builder;
    const auto         eff  = builder.DescribeSettings(cookCfg, "android", {{"maxSize", "512"}, {"generateMip", "false"}});
    const auto         find = [&eff](const std::string &key) {
        for (const auto &[k, v] : eff) {
            if (k == key) {
                return v;
            }
        }
        return std::string{};
    };
    EXPECT_EQ(find("maxSize"), "512");
    EXPECT_EQ(find("generateMip"), "false");
    EXPECT_EQ(find("encode"), "ASTC");
    EXPECT_EQ(find("block"), "4");
}

TEST(CookConfigTest, OverrideBeatsTargetBaselineAndPerTargetFormats)
{
    CookConfig cookCfg;
    ASSERT_TRUE(cookCfg.Parse(R"({
      "targets": {
        "windows": { "image": { "encode": "BC7", "srgb": true, "maxSize": 2048, "generateMip": true } },
        "android": { "image": { "encode": "ASTC", "block": 4, "srgb": true, "maxSize": 1024, "generateMip": true } }
      }
    })"));

    AuroraImageBuilder builder;

    // Asset override wins over the target baseline for the keys it sets; unset keys keep baseline.
    const auto  effective = builder.MakeSettings(cookCfg, "windows", {{"encode", "ASTC"}, {"block", "6"}, {"maxSize", "512"}});
    const auto *values    = effective.GetAsConst<ImageCookSettings>();
    ASSERT_NE(values, nullptr);
    EXPECT_EQ(values->encode, ImageEncode::ASTC);
    EXPECT_EQ(values->block, 6u);
    EXPECT_EQ(values->maxSize, 512u);
    EXPECT_TRUE(values->generateMip);

    const auto  pcAny     = builder.MakeBaselineSettings(cookCfg, "windows");
    const auto  mobileAny = builder.MakeBaselineSettings(cookCfg, "android");
    const auto *pc        = pcAny.GetAsConst<ImageCookSettings>();
    const auto *mobile    = mobileAny.GetAsConst<ImageCookSettings>();
    ASSERT_NE(pc, nullptr);
    ASSERT_NE(mobile, nullptr);
    EXPECT_EQ(pc->encode, ImageEncode::BC7);
    EXPECT_EQ(mobile->encode, ImageEncode::ASTC);
}

TEST(CookAssetWriterTest, BuilderKeepsColorSpaceForUncompressedProductsAndPreservesHdrFormat)
{
    const auto directory = std::filesystem::temp_directory_path() / ("sky_image_color_marker_" + Uuid::Create().ToString());
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    NativeFileSystemPtr files  = new NativeFileSystem(FilePath(directory));
    auto                source = MakeKtx1();
    {
        std::ofstream output(directory / "source.ktx", std::ios::binary);
        output.write(reinterpret_cast<const char *>(source.data()), source.size());
    }
    auto *manager = AssetManager::Get();
    manager->RegisterAssetHandler<Texture>();
    manager->AddAssetProductBundle(new AssetProductBundle(files, "color_marker"));
    AuroraImageBuilder builder;
    uint32_t           seed = 88010;
    for (const bool mip : {false, true})
        for (const bool srgb : {false, true}) {
            ImageCookSettings settings;
            settings.encode      = ImageEncode::NONE;
            settings.srgb        = srgb;
            settings.generateMip = mip;

            AssetBuildRequest request;
            request.file             = files->OpenFile("source.ktx");
            request.assetInfo        = new AssetSourceInfo();
            request.assetInfo->uuid  = Uuid::CreateWithSeed(seed++);
            request.assetInfo->path  = FilePath("source.ktx");
            request.assetInfo->ext   = ".ktx";
            request.target           = "color_marker";
            request.resolvedSettings = Any(settings);
            AssetBuildResult result;
            builder.Request(request, result);
            ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;
            const auto cooked = manager->LoadAsset<Texture>(request.assetInfo->uuid);
            ASSERT_TRUE(cooked);
            cooked->BlockUntilLoaded();
            ASSERT_TRUE(cooked->IsLoaded());
            EXPECT_EQ(cooked->Data().format, srgb ? PixelFormat::RGBA8_SRGB : PixelFormat::RGBA8_UNORM);
            EXPECT_EQ(cooked->Data().mipLevels, mip ? 2u : 1u);
        }
    {
        std::ofstream hdr(directory / "source.hdr", std::ios::binary);
        hdr << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
        const char pixel[]{char(128), char(64), char(32), char(129)};
        hdr.write(pixel, 4);
    }
    ImageCookSettings hdrSettings;
    hdrSettings.encode      = ImageEncode::NONE;
    hdrSettings.srgb        = true;
    hdrSettings.generateMip = false;
    AssetBuildRequest request;
    request.file             = files->OpenFile("source.hdr");
    request.assetInfo        = new AssetSourceInfo();
    request.assetInfo->uuid  = Uuid::CreateWithSeed(seed);
    request.assetInfo->path  = FilePath("source.hdr");
    request.assetInfo->ext   = ".hdr";
    request.target           = "color_marker";
    request.resolvedSettings = Any(hdrSettings);
    AssetBuildResult result;
    builder.Request(request, result);
    ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;
    const auto hdr = manager->LoadAsset<Texture>(request.assetInfo->uuid);
    ASSERT_TRUE(hdr);
    hdr->BlockUntilLoaded();
    ASSERT_TRUE(hdr->IsLoaded());
    EXPECT_EQ(hdr->Data().format, PixelFormat::RGBA32_SFLOAT);
}

TEST(CookAssetWriterTest, RejectsBc7WithoutRegisteredEncoder)
{
    const auto directory = std::filesystem::temp_directory_path() / ("sky_image_bc7_reject_" + Uuid::Create().ToString());
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};

    NativeFileSystemPtr files  = new NativeFileSystem(FilePath(directory));
    const auto          source = MakeKtx1();
    {
        std::ofstream output(directory / "source.ktx", std::ios::binary);
        output.write(reinterpret_cast<const char *>(source.data()), static_cast<std::streamsize>(source.size()));
    }

    auto *manager = AssetManager::Get();
    manager->RegisterAssetHandler<Texture>();
    manager->AddAssetProductBundle(new AssetProductBundle(files, "bc7_test"));
    AuroraImageBuilder builder;

    ImageCookSettings bc7Settings;
    bc7Settings.encode      = ImageEncode::BC7;
    bc7Settings.srgb        = true;
    bc7Settings.generateMip = false;

    AssetBuildRequest request;
    request.file             = files->OpenFile("source.ktx");
    request.assetInfo        = new AssetSourceInfo();
    request.assetInfo->uuid  = Uuid::Create();
    request.assetInfo->path  = FilePath("source.ktx");
    request.assetInfo->ext   = ".ktx";
    request.target           = "bc7_test";
    request.resolvedSettings = Any(bc7Settings);
    AssetBuildResult result;
    builder.Request(request, result);
    EXPECT_EQ(result.retCode, AssetBuildRetCode::FAILED);
    EXPECT_FALSE(result.error.empty());
}

TEST(CookAssetWriterTest, ImageBuilderPlatformDependentAndHdrSkipsLdrCompression)
{
    AuroraImageBuilder builder;
    EXPECT_TRUE(builder.IsPlatformDependent());

    std::error_code tmpEc;
    const auto      directory = std::filesystem::temp_directory_path(tmpEc) / ("sky_image_hdr_astc_" + Uuid::Create().ToString());
    ASSERT_FALSE(tmpEc);
    std::filesystem::create_directories(directory, tmpEc);
    ASSERT_FALSE(tmpEc);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};

    NativeFileSystemPtr files = new NativeFileSystem(FilePath(directory));
    {
        std::ofstream hdr(directory / "env.hdr", std::ios::binary);
        hdr << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 2\n";
        for (int i = 0; i < 4; ++i) {
            const char pixel[]{char(128), char(64), char(32), char(129)};
            hdr.write(pixel, 4);
        }
    }

    auto *manager = AssetManager::Get();
    manager->RegisterAssetHandler<Texture>();
    manager->AddAssetProductBundle(new AssetProductBundle(files, "hdr_astc"));
    manager->AddAssetProductBundle(new AssetProductBundle(files, "hdr_bc7"));

    ImageCookSettings astcSettings;
    astcSettings.encode      = ImageEncode::ASTC;
    astcSettings.block       = 4;
    astcSettings.quality     = Quality::FAST;
    astcSettings.srgb        = true;
    astcSettings.generateMip = false;

    AssetBuildRequest request;
    request.file             = files->OpenFile("env.hdr");
    request.assetInfo        = new AssetSourceInfo();
    request.assetInfo->uuid  = Uuid::Create();
    request.assetInfo->path  = FilePath("env.hdr");
    request.assetInfo->ext   = ".hdr";
    request.target           = "hdr_astc";
    request.resolvedSettings = Any(astcSettings);
    AssetBuildResult result;
    builder.Request(request, result);
    ASSERT_EQ(result.retCode, AssetBuildRetCode::SUCCESS) << result.error;

    const auto cooked = manager->LoadAsset<Texture>(request.assetInfo->uuid);
    ASSERT_TRUE(cooked);
    cooked->BlockUntilLoaded();
    ASSERT_TRUE(cooked->IsLoaded());
    EXPECT_EQ(cooked->Data().format, PixelFormat::RGBA32_SFLOAT);

    // HDR must also succeed under a BC7 target config on platforms without ISPC BC7 support.
    ImageCookSettings bc7Settings;
    bc7Settings.encode      = ImageEncode::BC7;
    bc7Settings.quality     = Quality::FAST;
    bc7Settings.srgb        = true;
    bc7Settings.generateMip = false;

    AssetBuildRequest bc7Request;
    bc7Request.file             = files->OpenFile("env.hdr");
    bc7Request.assetInfo        = new AssetSourceInfo();
    bc7Request.assetInfo->uuid  = Uuid::Create();
    bc7Request.assetInfo->path  = FilePath("env.hdr");
    bc7Request.assetInfo->ext   = ".hdr";
    bc7Request.target           = "hdr_bc7";
    bc7Request.resolvedSettings = Any(bc7Settings);
    AssetBuildResult bc7Result;
    builder.Request(bc7Request, bc7Result);
    ASSERT_EQ(bc7Result.retCode, AssetBuildRetCode::SUCCESS) << bc7Result.error;
    const auto bc7Cooked = manager->LoadAsset<Texture>(bc7Request.assetInfo->uuid);
    ASSERT_TRUE(bc7Cooked);
    bc7Cooked->BlockUntilLoaded();
    ASSERT_TRUE(bc7Cooked->IsLoaded());
    EXPECT_EQ(bc7Cooked->Data().format, PixelFormat::RGBA32_SFLOAT);

    // Direct ImageCompressor call on float HDR format fails explicitly instead of emitting garbage blocks.
    auto                     hdrObj  = ImageObject::CreateImage2D(4, 4, PixelFormat::RGBA32_SFLOAT);
    auto                     compObj = CompressedImage::CreateFromImageObject(hdrObj, PixelFormat::ASTC_4x4_UNORM_BLOCK);
    ImageCompressor::Payload payload;
    payload.image         = hdrObj;
    payload.compressed    = compObj;
    payload.config.encode = ImageEncode::ASTC;
    payload.config.block  = 4;
    payload.mip           = 0;
    ImageCompressor compressor(payload);
    compressor.DoWork();
    EXPECT_FALSE(compressor.HasSucceeded());
    EXPECT_FALSE(compressor.GetError().empty());
}

TEST(CookSourceTest, KtxParserRejectsMalformedHeadersAndOverflowingOffsets)
{
    CookImageSource existing;
    existing.asset.width = 42;

    // Truncated KTX1 (< 64 bytes).
    std::vector<uint8_t> shortKtx1 = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x31, 0x31, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 0};
    EXPECT_FALSE(LoadKtx(shortKtx1, existing));
    EXPECT_EQ(existing.asset.width, 42u);

    // KTX1 with kvBytes larger than buffer.
    auto           badKv = MakeKtx1();
    const uint32_t huge  = 0x7FFFFFFFu;
    std::memcpy(badKv.data() + 60, &huge, sizeof(huge));
    EXPECT_FALSE(LoadKtx(badKv, existing));
    EXPECT_EQ(existing.asset.width, 42u);

    // KTX1 with zero height.
    auto           zeroH = MakeKtx1();
    const uint32_t zero  = 0u;
    std::memcpy(zeroH.data() + 40, &zero, sizeof(zero));
    EXPECT_FALSE(LoadKtx(zeroH, existing));
    EXPECT_EQ(existing.asset.width, 42u);

    // KTX2 with levelCount exceeding level index table bytes.
    std::vector<uint8_t> badKtx2(80, 0);
    const uint8_t        ktx2Magic[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    std::memcpy(badKtx2.data(), ktx2Magic, 12);
    const uint32_t vkRgba8 = 37;
    const uint32_t dim     = 4;
    const uint32_t levels  = 8;
    std::memcpy(badKtx2.data() + 12, &vkRgba8, 4);
    std::memcpy(badKtx2.data() + 20, &dim, 4);
    std::memcpy(badKtx2.data() + 24, &dim, 4);
    std::memcpy(badKtx2.data() + 40, &levels, 4);
    EXPECT_FALSE(LoadKtx(badKtx2, existing));
    EXPECT_EQ(existing.asset.width, 42u);
}
