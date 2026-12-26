//
// Shared helpers for AssetTool subcommands (pack, audit, emit-shader-usage).
//

#pragma once

#include <aurora/rhi/ShaderArtifact.h>
#include <core/file/PackageWriter.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetProduct.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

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

    aurora::ShaderPlatform ParseShaderPlatformName(std::string_view name);

    bool IsPathWithinRoot(const std::filesystem::path &candidate,
                          const std::filesystem::path &canonicalRoot,
                          bool                         requireRegularFile = false);

    bool FindPrimarySkyproj(const std::filesystem::path &projectDir, std::filesystem::path &outPath);

    bool LoadProjectAndPreset(const std::filesystem::path &projectDir,
                              const std::string           &presetName,
                              ProjectDescriptor           &outProject,
                              bool                        &outHasProject,
                              ExportPreset                &outPreset,
                              bool                        &outHasPreset,
                              std::string                 &error);

    ProductStatus VerifyCatalogEntryAgainstProduct(const AssetCatalogEntry &entry, const std::string &bundleKey, bool verifyPayload);

    ProductStatus WriteGroupedPackage(const std::filesystem::path                    &outputDir,
                                      const std::string                              &packageId,
                                      uint64_t                                        volumeLimitBytes,
                                      const std::string                              &shaderCachePackaging,
                                      const std::vector<ExportPresetChunkRule>       &chunkRules,
                                      const std::unordered_map<std::string, uint32_t> &productPathToChunk,
                                      std::vector<PackageWriteEntry>                  entries,
                                      PackageWriteResult                             &outWritten);

} // namespace sky::asset_tool
