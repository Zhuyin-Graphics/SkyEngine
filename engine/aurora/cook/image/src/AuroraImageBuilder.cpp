//
// Aurora image builder (see AuroraImageBuilder.h).
//

#include <aurora/cook/image/AuroraImageBuilder.h>

#include <aurora/adaptor/assets/ImageAsset.h>
#include <aurora/cook/image/IImageBlockEncoder.h>
#include <aurora/cook/image/ImageAssetWriter.h>
#include <aurora/cook/image/ImageCompressor.h>
#include <aurora/cook/image/ImageConverter.h>
#include <aurora/cook/image/ImageMipGen.h>
#include <aurora/cook/image/ImageResizer.h>
#include <aurora/cook/image/ImageSource.h>

#include <framework/asset/AssetManager.h>
#include <framework/asset/CookSettingsCodec.h>
#include <framework/serialization/SerializationContext.h>

#include <core/logger/Logger.h>
#include <core/type/TypeInfo.h>

#include <string>
#include <vector>

static const char *TAG = "AuroraImageBuilder";

namespace sky::aurora {

    namespace {

        void CommitImageBulk(Asset<Texture> &asset)
        {
            auto &data    = asset.Data();
            data.dataSize = data.rawData.size();
            if (!data.rawData.empty()) {
                asset.AddBulk(data.rawData.data(), data.rawData.size());
                data.rawData.clear();
            }
        }

        bool DetectAlpha(const cook::ImageObject &image)
        {
            if (image.mips.empty() || image.pixelSize != 4) {
                return false;
            }
            const auto    &mip   = image.mips[0];
            const uint8_t *data  = mip.data.get();
            const uint32_t count = mip.width * mip.height;
            for (uint32_t i = 0; i < count; ++i) {
                if (data[i * 4 + 3] != 255) {
                    return true;
                }
            }
            return false;
        }

        const char *EncodeName(cook::ImageEncode encode)
        {
            switch (encode) {
            case cook::ImageEncode::BC7: return "BC7";
            case cook::ImageEncode::ASTC: return "ASTC";
            default: return "NONE";
            }
        }

        const char *QualityToken(cook::Quality quality)
        {
            switch (quality) {
            case cook::Quality::ULTRA_FAST: return "ULTRA_FAST";
            case cook::Quality::VERY_FAST: return "VERY_FAST";
            case cook::Quality::FAST: return "FAST";
            case cook::Quality::BASIC: return "BASIC";
            case cook::Quality::SLOW: return "SLOW";
            default: return "FAST";
            }
        }

        void ResizeToLimit(const cook::ImageObjectPtr &image, uint32_t maxSize)
        {
            if (maxSize == 0) {
                return;
            }
            const uint32_t              beforeW = image->width;
            const uint32_t              beforeH = image->height;
            cook::ImageResizer::Payload resize;
            resize.image     = image;
            resize.maxWidth  = maxSize;
            resize.maxHeight = maxSize;
            cook::ImageResizer(resize).DoWork();
            LOG_I(TAG, "  resize: %ux%u -> %ux%u (max %u)", beforeW, beforeH, image->width, image->height, maxSize);
        }

        cook::ImageObjectPtr GenerateMipChain(const cook::ImageObjectPtr &image, bool srgb)
        {
            auto linear   = cook::ImageObject::CreateImage2D(image->width, image->height, image->format);
            linear->depth = image->depth;
            linear->FillMip0();

            cook::ImageConverter::Payload toLinear;
            toLinear.src   = image;
            toLinear.dst   = linear;
            toLinear.gamma = srgb ? 2.2f : 1.f;
            cook::ImageConverter(toLinear).DoWork();

            cook::ImageMipGen::Payload mipGen;
            mipGen.image = linear;
            mipGen.type  = cook::MipGenType::Kaiser;
            cook::ImageMipGen(mipGen).DoWork();

            auto                          finalImage = cook::ImageObject::CreateFromImage(linear);
            cook::ImageConverter::Payload toSrgb;
            toSrgb.src   = linear;
            toSrgb.dst   = finalImage;
            toSrgb.gamma = srgb ? 1.f / 2.2f : 1.f;
            cook::ImageConverter(toSrgb).DoWork();

            LOG_I(TAG, "  mipgen: %u levels (%ux%u)", static_cast<uint32_t>(finalImage->mips.size()), finalImage->width, finalImage->height);
            return finalImage;
        }

        bool CompressAndEmit(const cook::ImageObjectPtr   &image,
                             const cook::ImageBuildConfig &config,
                             ImageAssetType                assetType,
                             ImageAssetData               &out,
                             std::string                  &error)
        {
            const PixelFormat pixelFormat = cook::ResolveImageFormat(config);
            const bool        isLdr8      = image->format == PixelFormat::RGBA8_UNORM || image->format == PixelFormat::RGBA8_SRGB;
            if (config.IsCompressed() && assetType == ImageAssetType::TEXTURE_2D && isLdr8) {
                const bool hasAlpha   = DetectAlpha(*image);
                auto       compressed = cook::CompressedImage::CreateFromImageObject(image, pixelFormat);
                for (uint32_t mip = 0; mip < image->mips.size(); ++mip) {
                    cook::ImageCompressor::Payload compress;
                    compress.image      = image;
                    compress.compressed = compressed;
                    compress.config     = config;
                    compress.mip        = mip;
                    compress.hasAlpha   = hasAlpha;
                    cook::ImageCompressor worker(compress);
                    worker.DoWork();
                    if (!worker.HasSucceeded()) {
                        error = worker.GetError().empty() ? "image block compression failed" : worker.GetError();
                        return false;
                    }
                }
                LOG_I(TAG, "  compress: format=%u mips=%u alpha=%d", static_cast<uint32_t>(pixelFormat), static_cast<uint32_t>(image->mips.size()),
                      hasAlpha ? 1 : 0);
                cook::WriteImageAsset(*compressed, assetType, out);
            } else {
                if (config.IsCompressed() && !isLdr8) {
                    LOG_I(TAG, "  HDR/non-RGBA8 source preserves uncompressed format=%u", static_cast<uint32_t>(image->format));
                } else {
                    LOG_I(TAG, "  emit uncompressed: format=%u mips=%u", static_cast<uint32_t>(pixelFormat),
                          static_cast<uint32_t>(image->mips.size()));
                }
                cook::WriteImageAsset(*image, assetType, out);
                if (isLdr8 && (pixelFormat == PixelFormat::RGBA8_UNORM || pixelFormat == PixelFormat::RGBA8_SRGB)) {
                    out.format = pixelFormat;
                }
            }
            return true;
        }

    } // namespace

    std::string_view AuroraImageBuilder::QueryType(const std::string &) const
    {
        return AssetTraits<Texture>::ASSET_TYPE;
    }

    uint32_t AuroraImageBuilder::GetVersion() const
    {
        return cook::ImageBlockEncoderRegistry::Get()->ComputeFingerprint(2u);
    }

    uint32_t AuroraImageBuilder::GetVersionForSettings(const Any &resolvedSettings) const
    {
        if (const auto *cfg = resolvedSettings.GetAsConst<cook::ImageCookSettings>(); cfg != nullptr) {
            return cook::ImageBlockEncoderRegistry::Get()->ComputeFingerprintFor(cfg->encode, 2u);
        }
        return GetVersion();
    }

    const TypeInfoRT *AuroraImageBuilder::GetSettingsType() const
    {
        return TypeInfoObj<cook::ImageCookSettings>::Get()->RtInfo();
    }

    bool AuroraImageBuilder::ValidateSettings(const Any &settings, std::string &error) const
    {
        const auto *cfg = settings.GetAsConst<cook::ImageCookSettings>();
        if (cfg == nullptr) {
            error = "Image cook settings type mismatch";
            return false;
        }
        return cook::ValidateImageCookSettings(*cfg, error);
    }

    void AuroraImageBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error.clear();

        if (!request.assetInfo || request.file == nullptr) {
            result.error = "no source file";
            return;
        }

        cook::ImageCookSettings config;
        if (!ResolveRequestSettings(request, config, result.error)) {
            return;
        }

        LOG_I(TAG, "cook texture '%s': target='%s' overrides=%u", request.assetInfo->path.GetStr().c_str(), request.target.c_str(),
              static_cast<uint32_t>(request.settings.size()));
        LOG_I(TAG, "  config: encode=%s srgb=%d quality=%s block=%u maxSize=%u generateMip=%d", EncodeName(config.encode), config.srgb ? 1 : 0,
              QualityToken(config.quality), config.block, config.maxSize, config.generateMip ? 1 : 0);

        std::vector<uint8_t> bytes;
        if (!request.file->ReadBin(bytes) || bytes.empty()) {
            LOG_E(TAG, "failed to read source %s", request.assetInfo->path.GetStr().c_str());
            result.error = "failed to read source";
            return;
        }

        auto asset = CreateProduct<Texture>(request, result);
        if (!asset) {
            return;
        }

        const std::string &ext       = request.assetInfo->ext;
        auto              &imageData = asset->Data();

        cook::CookImageSource source;
        if (ext == ".ktx") {
            if (!cook::LoadKtx(bytes, source)) {
                LOG_E(TAG, "ktx decode failed: %s", request.assetInfo->path.GetStr().c_str());
                result.error = "ktx decode failed";
                return;
            }
            LOG_I(TAG, "  decode ktx: precompressed=%d bytes=%u", source.precompressed ? 1 : 0, static_cast<uint32_t>(bytes.size()));
        } else {
            auto image = cook::LoadStbImage(bytes, ext == ".hdr");
            if (!image) {
                LOG_E(TAG, "image decode failed: %s", request.assetInfo->path.GetStr().c_str());
                result.error = "image decode failed";
                return;
            }
            source.image     = image;
            source.assetType = ImageAssetType::TEXTURE_2D;
            LOG_I(TAG, "  decode '%s': %ux%u", ext.c_str(), image->width, image->height);
        }

        if (source.precompressed) {
            imageData = source.asset;
            CommitImageBulk(*asset);
            FinishProduct(asset, request, result);
            return;
        }

        cook::ImageObjectPtr image     = source.image;
        const ImageAssetType assetType = source.assetType;

        const bool isLdr8 = image->format == PixelFormat::RGBA8_UNORM || image->format == PixelFormat::RGBA8_SRGB;
        if (isLdr8 && config.IsCompressed() && assetType == ImageAssetType::TEXTURE_2D &&
            !cook::ImageBlockEncoderRegistry::Get()->HasEncoder(config.encode)) {
            result.error = cook::FormatMissingBlockEncoderError(config.encode);
            LOG_E(TAG, "%s", result.error.c_str());
            return;
        }

        ResizeToLimit(image, config.maxSize);
        if (config.generateMip) {
            image = GenerateMipChain(image, config.srgb);
        }
        if (!CompressAndEmit(image, config, assetType, imageData, result.error)) {
            return;
        }

        CommitImageBulk(*asset);
        FinishProduct(asset, request, result);
        if (result.retCode == AssetBuildRetCode::SUCCESS) {
            LOG_I(TAG, "  saved texture '%s' target='%s'", request.assetInfo->path.GetStr().c_str(), request.target.c_str());
        }
    }

} // namespace sky::aurora
