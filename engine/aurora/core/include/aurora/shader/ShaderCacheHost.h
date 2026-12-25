#pragma once

#include <aurora/shader/ShaderLocalCache.h>

#include <span>
#include <string>
#include <string_view>

namespace sky::aurora {

    struct ShaderCacheHostConfig {
        std::string overrideDir;
        bool        disabled = false;
    };

    // Parses `--shader-cache <dir>`, `--shader-cache=<dir>`, and `--no-shader-cache`.
    void ParseShaderCacheHostArgs(std::span<const char *const> args, ShaderCacheHostConfig &out);

    // Resolution order: CLI override > SKY_SHADER_CACHE=0 / SKY_SHADER_CACHE_DIR > <platformCachePath>/shaders.
    std::string ResolveDevelopmentShaderCacheDir(const ShaderCacheHostConfig &cfg = {}, std::string_view platformCachePath = {});

    // Configures process-wide ShaderCacheService with a verified writable local DDC root.
    bool ConfigureShaderCacheHost(const ShaderCacheHostConfig &cfg = {}, std::string_view platformCachePath = {}, ShaderCacheOptions options = {});

    void ShutdownShaderCacheHost();

    void LogShaderCacheSummary(const char *tag, const char *phase);

} // namespace sky::aurora
