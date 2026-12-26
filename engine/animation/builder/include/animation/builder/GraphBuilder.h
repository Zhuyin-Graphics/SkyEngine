#pragma once

#include <framework/asset/AssetBuilder.h>

namespace sky::animation {

    class GraphBuilder final : public AssetBuilder {
    public:
        const std::vector<std::string> &GetExtensions() const override
        {
            static const std::vector<std::string> kExts = {".graph"};
            return kExts;
        }
        std::string_view QueryType(const std::string &ext) const override;
        ProductStatus    GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const override;
        void             Request(const AssetBuildRequest &request, AssetBuildResult &result) override;
    };

} // namespace sky::animation
