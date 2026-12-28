//
// Shared helpers for AssetTool subcommands (pack, audit, emit-shader-usage).
//

#pragma once

#include <aurora/rhi/ShaderArtifact.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetProduct.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>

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

    aurora::ShaderPlatform ParseShaderPlatformName(std::string_view name);

    bool ParseJsonFile(const std::filesystem::path &path, rapidjson::Document &out, std::string &error);

    bool IsPathWithinRoot(const std::filesystem::path &candidate,
                          const std::filesystem::path &canonicalRoot,
                          bool                         requireRegularFile = false);

    bool FindPrimarySkyproj(const std::filesystem::path &projectDir, std::filesystem::path &outPath);

    bool LoadExportPreset(const std::filesystem::path &projectDir,
                          const std::string           &presetName,
                          ExportPreset                &outPreset,
                          std::string                 &error);

    bool LoadProjectAndPreset(const std::filesystem::path &projectDir,
                              const std::string           &presetName,
                              ProjectDescriptor           &outProject,
                              bool                        &outHasProject,
                              ExportPreset                &outPreset,
                              bool                        &outHasPreset,
                              std::string                 &error);

    ProductStatus VerifyCatalogEntryAgainstProduct(const AssetCatalogEntry &entry, const std::string &bundleKey, bool verifyPayload);

} // namespace sky::asset_tool
