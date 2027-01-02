#pragma once

#include <framework/asset/AssetBuilder.h>

namespace sky::softbody {
    class SoftBodyBuilder final : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }
        bool IsPlatformDependent() const override
        {
            return true;
        }
        bool             AppendExtraCookKeyBytes(const CookConfig     &config,
                                                 const std::string    &target,
                                                 const Any            &resolvedSettings,
                                                 std::vector<uint8_t> &out) const override;
        std::string_view QueryType(const std::string &extension) const override;
        ProductStatus    GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override;
        void             Request(const AssetBuildRequest &request, AssetBuildResult &result) override;

    private:
        std::vector<std::string> extensions{".softbodyrig"};
    };
} // namespace sky::softbody
