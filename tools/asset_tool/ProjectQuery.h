//
// Single C++ source of truth for project resource discovery, CookConfig target
// canonicalization, shader target resolution, and `AssetTool query` JSON output.
//

#pragma once

#include <framework/asset/CookConfig.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>

#include <rapidjson/document.h>

#include <filesystem>
#include <string>
#include <vector>

namespace sky::asset_tool {

    struct LoadedResourceConfig {
        std::filesystem::path path;
        rapidjson::Document   doc;
    };

    struct ProjectQueryOptions {
        std::filesystem::path    engineDir;
        std::filesystem::path    projectDir;
        std::string              presetName;
        std::string              requestedTarget;
        std::string              requestedPlatform;
        std::filesystem::path    modulesManifestOverride;
        std::vector<std::string> explicitShaderTargets;
    };

    struct ResolvedTargetAndShaders {
        std::string              requestedTarget;
        std::string              canonicalTarget;
        std::string              platform;
        bool                     isConcrete = false;
        std::vector<std::string> shaderTargets;
        std::string              spirv;
        CookConfig               cookConfig;
    };

    bool CollectProjectResourceConfigs(const std::filesystem::path       &engineDir,
                                       const std::filesystem::path       &projectDir,
                                       const ProjectDescriptor           *descriptor,
                                       const std::filesystem::path       &modulesManifestOverride,
                                       std::vector<LoadedResourceConfig> &outConfigs,
                                       std::string                       &error);

    bool ResolveEffectiveTargetAndShaders(const std::filesystem::path    &engineDir,
                                          const std::filesystem::path    &projectDir,
                                          const std::string              &requestedTarget,
                                          const std::string              &requestedPlatform,
                                          const std::string              &presetName,
                                          const std::vector<std::string> &explicitShaderTargets,
                                          ResolvedTargetAndShaders       &outResult,
                                          std::string                    &error,
                                          const ExportPreset             *preloadedPreset = nullptr);

    int RunProjectQueryCommand(const ProjectQueryOptions &options);

} // namespace sky::asset_tool
