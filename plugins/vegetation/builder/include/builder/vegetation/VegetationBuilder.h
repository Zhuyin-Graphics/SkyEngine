//
// Created on 2026/12/23.
//

#pragma once

#include <framework/asset/AssetBuilder.h>

namespace sky::builder {

    class VegetationBuilder : public AssetBuilder {
    public:
        VegetationBuilder()           = default;
        ~VegetationBuilder() override = default;

        const std::vector<std::string> &GetExtensions() const override
        {
            return extensions;
        }

        std::string_view QueryType(const std::string &ext) const override;
        void             Request(const AssetBuildRequest &request, AssetBuildResult &result) override;

    private:
        std::vector<std::string> extensions = {".vegetation"};
    };

} // namespace sky::builder
