//
// Aurora image asset builder: decode -> resize -> linearize -> mip -> compress
// -> aurora ImageAssetData, driven by reflected ImageCookSettings from cook_targets.jsonc.
//

#pragma once

#include <aurora/cook/image/ImageCookSettings.h>
#include <framework/asset/AssetBuilder.h>

#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    class AuroraImageBuilder : public AssetBuilder {
    public:
        AuroraImageBuilder()           = default;
        ~AuroraImageBuilder() override = default;

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }
        std::string_view QueryType(const std::string &) const override;
        uint32_t         GetVersion() const override;
        uint32_t         GetVersionForSettings(const Any &resolvedSettings) const override;

        bool IsPlatformDependent() const override
        {
            return true;
        }
        std::string_view GetSettingsDomain() const override
        {
            return "image";
        }
        const TypeInfoRT *GetSettingsType() const override;
        bool              ValidateSettings(const Any &settings, std::string &error) const override;

        void Request(const AssetBuildRequest &request, AssetBuildResult &result) override;

    private:
        std::vector<std::string> extensions = {".jpg", ".jpeg", ".png", ".hdr", ".ktx"};
    };

} // namespace sky::aurora
