//
// Registration and validation for reflected ImageCookSettings (see ImageCookSettings.h).
//

#include <aurora/cook/image/ImageCookSettings.h>

#include <framework/serialization/PropertyCommon.h>
#include <framework/serialization/SerializationContext.h>

namespace sky::aurora::cook {

    bool ValidateImageCookSettings(const ImageBuildConfig &config, std::string &error)
    {
        error.clear();
        if (config.encode >= ImageEncode::END) {
            error = "Image cook encode value is out of range";
            return false;
        }
        if (config.quality >= Quality::END) {
            error = "Image cook quality value is out of range";
            return false;
        }
        if (config.block != 4 && config.block != 6 && config.block != 8) {
            error = "Image ASTC block size must be 4, 6, or 8";
            return false;
        }
        return true;
    }

    void RegisterImageCookSettings()
    {
        auto *context = SerializationContext::Get();

        context->Register<ImageEncode>("ImageEncode")
            .EnumRange(ImageEncode::NONE, ImageEncode::END)
            .Enum(ImageEncode::NONE, "NONE")
            .Enum(ImageEncode::BC7, "BC7")
            .Enum(ImageEncode::ASTC, "ASTC");

        context->Register<Quality>("ImageQuality")
            .EnumRange(Quality::ULTRA_FAST, Quality::END)
            .Enum(Quality::ULTRA_FAST, "ULTRA_FAST")
            .Enum(Quality::VERY_FAST, "VERY_FAST")
            .Enum(Quality::FAST, "FAST")
            .Enum(Quality::BASIC, "BASIC")
            .Enum(Quality::SLOW, "SLOW");

        context->Register<ImageCookSettings>("ImageCookSettings")
            .Member<&ImageCookSettings::encode>("encode")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Encode")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(0))
            .Member<&ImageCookSettings::srgb>("srgb")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("sRGB")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(1))
            .Member<&ImageCookSettings::quality>("quality")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Quality")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(2))
            .Member<&ImageCookSettings::block>("block")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("ASTC Block")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(3))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(4.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(8.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_STEP), Any(2.0))
            .Member<&ImageCookSettings::maxSize>("maxSize")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Max Size")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(4))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MIN), Any(0.0))
            .Property(static_cast<uint32_t>(CommonPropertyKey::RANGE_MAX), Any(16384.0))
            .Member<&ImageCookSettings::generateMip>("generateMip")
            .Property(static_cast<uint32_t>(CommonPropertyKey::LABEL), Any(std::string("Generate Mips")))
            .Property(static_cast<uint32_t>(CommonPropertyKey::ORDER), Any(5));
    }

} // namespace sky::aurora::cook
