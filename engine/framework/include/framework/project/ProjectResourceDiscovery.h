//
// Created on 2027/01/02.
//

#pragma once

#include <framework/asset/CookConfig.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>

#include <rapidjson/document.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace sky {

    struct LoadedResourceConfig {
        std::filesystem::path path;
        rapidjson::Document   doc;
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

    bool IsKnownPlatformName(std::string_view name);

    bool FindPrimarySkyproj(const std::filesystem::path &projectDir, std::filesystem::path &outPath);

    bool LoadProjectExportPreset(const std::filesystem::path &projectDir,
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

} // namespace sky
