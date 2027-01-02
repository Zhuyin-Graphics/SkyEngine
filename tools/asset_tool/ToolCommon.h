//
// Shared helpers for AssetTool built-in subcommands (pack, audit, query, stage-shaders).
//

#pragma once

#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetProduct.h>

#include <rapidjson/document.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace sky::asset_tool {

    inline ProductStatus Invalid(std::string message)
    {
        return {ProductError::InvalidData, std::move(message)};
    }

    inline ProductStatus IoFail(std::string message)
    {
        return {ProductError::IOError, std::move(message)};
    }

    bool IsForbiddenShippingModule(std::string_view name);
    bool IsShippingDevOnlyConfig(std::string_view relLogical);

    bool ParseJsonFile(const std::filesystem::path &path, rapidjson::Document &out, std::string &error);

    bool IsPathWithinRoot(const std::filesystem::path &candidate,
                          const std::filesystem::path &canonicalRoot,
                          bool                         requireRegularFile = false);

    ProductStatus VerifyCatalogEntryAgainstProduct(const AssetCatalogEntry &entry, const std::string &bundleKey, bool verifyPayload);

} // namespace sky::asset_tool
