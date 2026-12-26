//
// Created on 2026/10/12.
//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sky {

    // Ordered key/value entry for CMake `cacheVariables` (serialized as a JSON object).
    struct ExportPresetCacheVariable {
        std::string key;
        std::string value;
        bool        operator==(const ExportPresetCacheVariable &) const = default;
    };

    // Edited as typed entries; serialized as the target-keyed object consumed by the shader cooker.
    struct ExportPresetShaderEnvironment {
        std::string              target;
        uint32_t                 codeFormat = 0; // Zero omits the override and selects the target default.
        std::string              profile;
        uint32_t                 minimumVersion       = 0;
        uint64_t                 requiredCapabilities = 0;
        uint32_t                 matrixLayout         = 0;
        std::vector<std::string> options;
        bool                     operator==(const ExportPresetShaderEnvironment &) const = default;
    };

    // Named non-overlapping delivery chunk rule (`base` and `shaders` are reserved).
    struct ExportPresetChunkRule {
        std::string              name;
        std::vector<std::string> roots;
        std::vector<std::string> pathPrefixes;
        bool                     operator==(const ExportPresetChunkRule &) const = default;
    };

    // One packaging distribution entry of `export_presets.json`.
    // Field set is defined by `configs/export_preset.schema.json` (single source of truth).
    struct ExportPreset {
        std::string name;
        std::string platform;   // android | harmonyos | ios | macos | windows | linux
        std::string cookTarget; // Optional cook_targets.jsonc target override (empty => platform).
        std::string variant     = "debug";
        std::string orientation = "landscape";

        std::string bundleId; // Platform install identity; required by packaged exports.
        std::string versionName = "1.0";
        int         versionCode = 1;

        // Apple signing / bundle.
        std::string signing = "auto"; // auto | off
        bool        bundle  = false;  // macOS .app
        std::string team;
        std::string signingIdentity;
        std::string provisioningProfile;

        // Content closure roots, dynamic extra roots, delivery chunks, and shader targets.
        std::vector<std::string>                   worlds;
        std::vector<std::string>                   extraRoots;
        std::vector<ExportPresetChunkRule>         chunks;
        std::vector<std::string>                   shaderTargets;
        std::vector<ExportPresetShaderEnvironment> shaderEnvironments;

        // Mobile ABI/API selection; keystore and ndkVersion are Android-specific.
        std::vector<std::string> abis;
        std::string              keystore;
        int                      compileSdk = 34;
        int                      minSdk     = 29;
        int                      targetSdk  = 33;
        std::string              ndkVersion = "28.1.13356709";

        // Runtime module packaging: dynamic | static.
        std::string packing = "dynamic";

        // Asset packaging (loose|pkg) and per-volume byte limit (0 = single volume).
        std::string assetPackaging            = "loose";
        uint64_t    assetPackagingVolumeBytes = 0;
        // Shader cache packaging: embedded (in base chunk) | separate (shaders chunk) | none.
        std::string shaderCachePackaging      = "embedded";

        // CMake build escape hatches (configure-time).
        std::vector<ExportPresetCacheVariable> cacheVariables;
        std::vector<std::string>               compileDefinitions;
        std::vector<std::string>               compileFlags;
        std::vector<std::string>               extraConfigureArgs;
        std::vector<std::string>               extraBuildArgs;
    };

    struct ExportPresets {
        bool                      hasDefaults = false;
        ExportPreset              defaults;
        std::vector<ExportPreset> presets;

        const ExportPreset *Find(const std::string &name) const;

        bool Load(const std::string &path);
        bool Save(const std::string &path) const;
    };

    // Owned by SerializationContext construction, alongside the framework types.
    class SerializationContext;
    void RegisterExportPresetReflection(SerializationContext *context);

} // namespace sky
