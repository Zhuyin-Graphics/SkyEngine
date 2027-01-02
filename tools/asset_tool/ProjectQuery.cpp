//
// Project query and shader staging subcommands for AssetTool (see ProjectQuery.h).
//

#include "ProjectQuery.h"

#include <core/file/FileSystem.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectResourceDiscovery.h>
#include <framework/project/ShaderSourceStager.h>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <cstdio>

namespace sky::asset_tool {

    namespace {

        bool CanonicalizePath(const std::filesystem::path &input, std::filesystem::path &out, std::string &error)
        {
            std::error_code ec;
            out = std::filesystem::weakly_canonical(input, ec);
            if (ec) {
                error = "failed to resolve path '" + input.string() + "': " + ec.message();
                return false;
            }
            return true;
        }

        bool ResolveProjectInput(const std::filesystem::path &projectArg,
                                 std::filesystem::path       &outProjectDir,
                                 std::filesystem::path       *outSkyprojPath,
                                 std::string                 &error)
        {
            outProjectDir.clear();
            if (outSkyprojPath != nullptr) {
                outSkyprojPath->clear();
            }
            if (projectArg.empty()) {
                return true;
            }
            std::error_code ec;
            if (std::filesystem::is_regular_file(ToNativeFsPath(projectArg), ec)) {
                if (projectArg.extension() != ".skyproj") {
                    error = "project path must be a directory or .skyproj file: " + projectArg.string();
                    return false;
                }
                std::filesystem::path canonicalSkyproj;
                if (!CanonicalizePath(projectArg, canonicalSkyproj, error)) {
                    return false;
                }
                outProjectDir = canonicalSkyproj.parent_path();
                if (outSkyprojPath != nullptr) {
                    *outSkyprojPath = std::move(canonicalSkyproj);
                }
                return true;
            }
            if (!std::filesystem::is_directory(ToNativeFsPath(projectArg), ec)) {
                error = "project directory does not exist: " + projectArg.string();
                return false;
            }
            if (!CanonicalizePath(projectArg, outProjectDir, error)) {
                return false;
            }
            if (outSkyprojPath != nullptr) {
                std::filesystem::path found;
                if (FindPrimarySkyproj(outProjectDir, found) && !CanonicalizePath(found, *outSkyprojPath, error)) {
                    return false;
                }
            }
            return true;
        }

    } // namespace

    int RunProjectQueryCommand(const ProjectQueryOptions &options)
    {
        if (options.engineDir.empty()) {
            std::fprintf(stderr, "AssetTool query requires --engine <dir>\n");
            return 1;
        }
        std::error_code engineEc;
        if (!std::filesystem::is_directory(ToNativeFsPath(options.engineDir), engineEc)) {
            std::fprintf(stderr, "AssetTool query failed: engine directory does not exist: %s\n", options.engineDir.string().c_str());
            return 1;
        }

        std::filesystem::path resolvedProjectDir;
        std::filesystem::path skyprojPath;
        std::string           error;
        if (!ResolveProjectInput(options.projectDir, resolvedProjectDir, &skyprojPath, error)) {
            std::fprintf(stderr, "AssetTool query failed: %s\n", error.c_str());
            return 1;
        }

        ProjectDescriptor descriptor;
        bool              hasDescriptor = false;
        if (!skyprojPath.empty()) {
            if (!descriptor.Read(skyprojPath.string())) {
                std::fprintf(stderr, "AssetTool query failed: invalid project descriptor '%s'\n", skyprojPath.string().c_str());
                return 1;
            }
            hasDescriptor = true;
        }

        ResolvedTargetAndShaders resolved;
        if (!ResolveEffectiveTargetAndShaders(options.engineDir, resolvedProjectDir, options.requestedTarget, options.requestedPlatform,
                                              options.presetName, options.explicitShaderTargets, resolved, error)) {
            std::fprintf(stderr, "AssetTool query failed: %s\n", error.c_str());
            return 1;
        }

        std::vector<LoadedResourceConfig> resourceConfigs;
        if (!CollectProjectResourceConfigs(options.engineDir, resolvedProjectDir, hasDescriptor ? &descriptor : nullptr,
                                           options.modulesManifestOverride, resourceConfigs, error)) {
            std::fprintf(stderr, "AssetTool query failed: %s\n", error.c_str());
            return 1;
        }

        rapidjson::StringBuffer                    buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        const auto                                 writeStr = [&](const std::string &s) {
            writer.String(s.data(), static_cast<rapidjson::SizeType>(s.size()));
        };

        writer.StartObject();
        writer.Key("schemaVersion");
        writer.Int(1);

        writer.Key("project");
        writer.StartObject();
        writer.Key("skyproj");
        writeStr(skyprojPath.empty() ? std::string{} : skyprojPath.generic_string());
        writer.Key("id");
        writeStr(hasDescriptor ? descriptor.id : std::string{});
        writer.Key("name");
        writeStr(hasDescriptor ? descriptor.name : std::string{});
        writer.Key("defaultScene");
        writeStr(hasDescriptor ? descriptor.defaultScene : std::string{});
        writer.EndObject();

        writer.Key("target");
        writer.StartObject();
        writer.Key("requested");
        writeStr(resolved.requestedTarget);
        writer.Key("canonical");
        writeStr(resolved.canonicalTarget);
        writer.Key("platform");
        writeStr(resolved.platform);
        writer.Key("isConcrete");
        writer.Bool(resolved.isConcrete);
        writer.Key("shaderTargets");
        writer.StartArray();
        for (const auto &t : resolved.shaderTargets) {
            writeStr(t);
        }
        writer.EndArray();
        writer.Key("spirv");
        writeStr(resolved.spirv);
        writer.EndObject();

        writer.Key("resourceConfigs");
        writer.StartArray();
        for (const auto &cfg : resourceConfigs) {
            writeStr(cfg.path.generic_string());
        }
        writer.EndArray();

        writer.Key("cookTargets");
        writer.StartObject();
        for (const auto &targetName : resolved.cookConfig.GetConcreteTargets()) {
            const auto *targetDef = resolved.cookConfig.FindTarget(targetName);
            const auto  shaderCfg = resolved.cookConfig.ResolveShaderConfig(targetName);
            writer.Key(targetName.data(), static_cast<rapidjson::SizeType>(targetName.size()));
            writer.StartObject();
            writer.Key("extends");
            writeStr(targetDef != nullptr ? targetDef->extends : std::string{});
            writer.Key("isConcrete");
            writer.Bool(true);
            writer.Key("shaderTargets");
            writer.StartArray();
            for (const auto &st : shaderCfg.targets) {
                writeStr(st);
            }
            writer.EndArray();
            writer.Key("spirv");
            writeStr(shaderCfg.spirv);
            writer.EndObject();
        }
        writer.EndObject();

        writer.EndObject();

        std::fwrite(buffer.GetString(), 1, buffer.GetSize(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
        return 0;
    }

    int RunStageShadersCommand(const StageShadersOptions &options)
    {
        if (options.engineDir.empty() || options.projectDir.empty() || options.destination.empty()) {
            std::fprintf(stderr, "AssetTool stage-shaders requires --engine <dir>, --project <dir>, and --destination <dir>\n");
            return 1;
        }
        std::filesystem::path resolvedProjectDir;
        std::filesystem::path skyprojPath;
        std::string           error;
        if (!ResolveProjectInput(options.projectDir, resolvedProjectDir, &skyprojPath, error)) {
            std::fprintf(stderr, "AssetTool stage-shaders failed: %s\n", error.c_str());
            return 1;
        }
        if (!skyprojPath.empty()) {
            ProjectDescriptor descriptor;
            if (!descriptor.Read(skyprojPath.string())) {
                std::fprintf(stderr, "AssetTool stage-shaders failed: invalid project descriptor '%s'\n", skyprojPath.string().c_str());
                return 1;
            }
            if (!StageProjectShaderSources(options.engineDir, descriptor, options.destination, error, options.modulesManifestOverride)) {
                std::fprintf(stderr, "AssetTool stage-shaders failed: %s\n", error.c_str());
                return 1;
            }
            return 0;
        }
        std::vector<LoadedResourceConfig> configs;
        if (!CollectProjectResourceConfigs(options.engineDir, resolvedProjectDir, nullptr, options.modulesManifestOverride, configs, error)) {
            std::fprintf(stderr, "AssetTool stage-shaders failed: %s\n", error.c_str());
            return 1;
        }
        std::vector<std::filesystem::path> configPaths;
        configPaths.reserve(configs.size());
        for (const auto &cfg : configs) {
            configPaths.push_back(cfg.path);
        }
        if (!StageShaderSourceInventory(configPaths, options.destination, error)) {
            std::fprintf(stderr, "AssetTool stage-shaders failed: %s\n", error.c_str());
            return 1;
        }
        return 0;
    }

} // namespace sky::asset_tool
