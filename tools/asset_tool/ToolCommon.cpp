//
// Shared helpers for AssetTool subcommands (see ToolCommon.h).
//

#include "ToolCommon.h"

#include <framework/asset/AssetManager.h>

#include <algorithm>
#include <utility>

namespace sky::asset_tool {

    bool IsForbiddenShippingModule(std::string_view name)
    {
        return name == "Aurora.ShaderCompiler" || name == "Aurora.Cook" || name == "AssetTool" || name.starts_with("Mcp") ||
               name.starts_with("SkyUsd") || name.starts_with("Sandbox") || name.ends_with(".Builder") ||
               name.ends_with(".Builder.Module") || name.ends_with(".Build") || name.ends_with(".Editor") ||
               name.find(".Editor.") != std::string_view::npos;
    }

    aurora::ShaderPlatform ParseShaderPlatformName(std::string_view name)
    {
        if (name == "windows") {
            return aurora::ShaderPlatform::WINDOWS;
        }
        if (name == "macos") {
            return aurora::ShaderPlatform::MACOS;
        }
        if (name == "ios") {
            return aurora::ShaderPlatform::IOS;
        }
        if (name == "android") {
            return aurora::ShaderPlatform::ANDROID_OS;
        }
        if (name == "linux") {
            return aurora::ShaderPlatform::LINUX;
        }
        if (name == "harmonyos") {
            return aurora::ShaderPlatform::HARMONYOS;
        }
        return aurora::ShaderPlatform::UNKNOWN;
    }

    bool IsPathWithinRoot(const std::filesystem::path &candidate, const std::filesystem::path &canonicalRoot, bool requireRegularFile)
    {
        std::error_code ec;
        if (requireRegularFile && !std::filesystem::is_regular_file(candidate, ec)) {
            return false;
        }
        const auto resolved = std::filesystem::weakly_canonical(candidate, ec);
        if (ec) {
            return false;
        }
        const auto rel = resolved.lexically_relative(canonicalRoot);
        return !rel.empty() && !rel.is_absolute() && rel.generic_string().rfind("..", 0) != 0;
    }

    bool FindPrimarySkyproj(const std::filesystem::path &projectDir, std::filesystem::path &outPath)
    {
        outPath.clear();
        if (projectDir.empty()) {
            return false;
        }
        std::error_code                    ec;
        std::vector<std::filesystem::path> skyprojFiles;
        for (const auto &entry : std::filesystem::directory_iterator(projectDir, ec)) {
            if (ec) {
                break;
            }
            std::error_code fileEc;
            if (entry.is_regular_file(fileEc) && entry.path().extension() == ".skyproj") {
                skyprojFiles.push_back(entry.path());
            }
        }
        std::sort(skyprojFiles.begin(), skyprojFiles.end());
        if (skyprojFiles.empty()) {
            return false;
        }
        outPath = std::move(skyprojFiles.front());
        return true;
    }

    bool LoadProjectAndPreset(const std::filesystem::path &projectDir,
                              const std::string           &presetName,
                              ProjectDescriptor           &outProject,
                              bool                        &outHasProject,
                              ExportPreset                &outPreset,
                              bool                        &outHasPreset,
                              std::string                 &error)
    {
        error.clear();
        outProject    = {};
        outHasProject = false;
        outPreset     = {};
        outHasPreset  = false;

        std::filesystem::path skyprojPath;
        if (FindPrimarySkyproj(projectDir, skyprojPath)) {
            if (!outProject.Read(skyprojPath.string())) {
                error = "failed to parse project descriptor: " + skyprojPath.string();
                return false;
            }
            outHasProject = true;
        }

        if (!presetName.empty()) {
            if (projectDir.empty()) {
                error = "--preset requires --project";
                return false;
            }
            ExportPresets loaded;
            if (!loaded.Load((projectDir / "export_presets.json").string())) {
                error = "failed to load or validate export_presets.json";
                return false;
            }
            const auto *found = loaded.Find(presetName);
            if (found == nullptr) {
                error = "export preset not found: " + presetName;
                return false;
            }
            outPreset    = *found;
            outHasPreset = true;
        }
        return true;
    }

    ProductStatus VerifyCatalogEntryAgainstProduct(const AssetCatalogEntry &entry, const std::string &bundleKey, bool verifyPayload)
    {
        AssetProductInspection inspected;
        const auto             inspectStatus = AssetManager::Get()->InspectProduct(entry.uuid, bundleKey, inspected);
        if (!inspectStatus) {
            return Invalid("product verification failed for " + entry.uuid.ToString() + ": " + inspectStatus.message);
        }
        if (entry.type != inspected.type || entry.headerSize != inspected.headerSize || entry.bulkSize != inspected.bulkSize ||
            entry.contentChecksum != inspected.checksum || entry.dependencies.size() != inspected.dependencies.size()) {
            return Invalid("catalog metadata mismatch for product: " + entry.uuid.ToString());
        }
        for (size_t d = 0; d < entry.dependencies.size(); ++d) {
            const uint32_t expectedFlag = d < inspected.dependencyFlags.size() ? inspected.dependencyFlags[d] : 0u;
            if (entry.dependencies[d].uuid != inspected.dependencies[d] || entry.dependencies[d].flags != expectedFlag) {
                return Invalid("catalog dependency mismatch for product: " + entry.uuid.ToString());
            }
        }
        if (verifyPayload) {
            const auto asset = AssetManager::Get()->LoadAsset(entry.uuid, AssetLoadPolicy::ProductsOnly);
            if (!asset) {
                return Invalid("failed to load packaged product: " + entry.uuid.ToString());
            }
            asset->BlockUntilLoaded();
            if (asset->GetStatus() != AssetBase::Status::LOADED || asset->GetLoadError() != AssetLoadError::None) {
                return Invalid("product decode failed for " + entry.uuid.ToString() + " (" +
                               AssetLoadErrorToString(asset->GetLoadError()) + ")");
            }
        }
        return {};
    }

    ProductStatus WriteGroupedPackage(const std::filesystem::path                     &outputDir,
                                      const std::string                               &packageId,
                                      uint64_t                                         volumeLimitBytes,
                                      const std::string                               &shaderCachePackaging,
                                      const std::vector<ExportPresetChunkRule>        &chunkRules,
                                      const std::unordered_map<std::string, uint32_t> &productPathToChunk,
                                      std::vector<PackageWriteEntry>                   entries,
                                      PackageWriteResult                              &outWritten)
    {
        PackageWriteGroup              baseGroup{"base", {}};
        PackageWriteGroup              shaderGroup{"shaders", {}};
        std::vector<PackageWriteGroup> customGroups(chunkRules.size());
        for (size_t i = 0; i < chunkRules.size(); ++i) {
            customGroups[i].name = chunkRules[i].name;
        }

        for (auto &entry : entries) {
            if (shaderCachePackaging == "separate" && entry.logicalPath.starts_with("products/shaders/")) {
                shaderGroup.entries.push_back(std::move(entry));
                continue;
            }
            const auto it = productPathToChunk.find(entry.logicalPath);
            if (it != productPathToChunk.end() && it->second > 0u && it->second <= customGroups.size()) {
                customGroups[it->second - 1u].entries.push_back(std::move(entry));
            } else {
                baseGroup.entries.push_back(std::move(entry));
            }
        }

        PackageWriteOptions writeOpts;
        writeOpts.outputDir        = outputDir;
        writeOpts.packageId        = packageId;
        writeOpts.volumeLimitBytes = volumeLimitBytes;
        if (!baseGroup.entries.empty()) {
            writeOpts.groups.push_back(std::move(baseGroup));
        }
        if (!shaderGroup.entries.empty()) {
            writeOpts.groups.push_back(std::move(shaderGroup));
        }
        for (auto &cg : customGroups) {
            if (!cg.entries.empty()) {
                writeOpts.groups.push_back(std::move(cg));
            }
        }

        outWritten = WritePackage(writeOpts);
        if (!outWritten.ok) {
            return Invalid(outWritten.error);
        }
        return {};
    }

} // namespace sky::asset_tool
