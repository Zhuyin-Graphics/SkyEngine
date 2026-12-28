//
// Canonical shader distribution.json v2 manifest and ShaderTargetEnvironment JSON codec.
//

#pragma once

#include <aurora/rhi/ShaderArtifact.h>
#include <core/file/FileSystem.h>

#include <rapidjson/document.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace sky::aurora {

    inline constexpr uint32_t SHADER_DISTRIBUTION_FORMAT_VERSION = 2u;

    struct ShaderDistributionManifest {
        uint32_t                                       formatVersion = SHADER_DISTRIBUTION_FORMAT_VERSION;
        ShaderPlatform                                 platform      = ShaderPlatform::UNKNOWN;
        std::vector<std::string>                       targets;
        std::map<std::string, ShaderTargetEnvironment> environments;
    };

    const char *ShaderPlatformJsonName(ShaderPlatform platform);

    // Parses and validates a canonical ShaderTargetEnvironment JSON object with pre-cast [0, END) enum checks.
    bool ReadShaderEnvironmentJson(const rapidjson::Value &value, ShaderTargetEnvironment &out);

    rapidjson::Value WriteShaderEnvironmentJson(const ShaderTargetEnvironment &environment, rapidjson::Document::AllocatorType &allocator);

    // Parses and validates a formatVersion 2 distribution.json payload without clobbering out on failure.
    bool ParseShaderDistributionJson(std::string_view jsonText, ShaderDistributionManifest &out, std::string &error);

    std::string SerializeShaderDistributionJson(const ShaderDistributionManifest &manifest);

    bool LoadShaderDistribution(IFileSystem &products, ShaderDistributionManifest &out, std::string &error);

    // Validates <targetName>/index.bin formatVersion and environment parity against expectedEnv.
    bool ValidateShaderTargetIndex(IFileSystem                   &products,
                                   std::string_view               targetName,
                                   const ShaderTargetEnvironment &expectedEnv,
                                   bool                           allowEmptyPaths,
                                   std::string                   &error);

    // Validates distribution.json, optional platform match, and optional <target>/index.bin v10 presence & parity.
    bool ValidateShaderDistribution(IFileSystem                &products,
                                    ShaderDistributionManifest &out,
                                    std::string                &error,
                                    bool                        requireIndices   = true,
                                    ShaderPlatform              expectedPlatform = ShaderPlatform::UNKNOWN);

} // namespace sky::aurora
