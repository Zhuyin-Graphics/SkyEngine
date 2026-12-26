//
// Single C++ source of truth for project resource discovery and target resolution (see ProjectQuery.h).
//

#include "ProjectQuery.h"

#include "ToolCommon.h"
#include <core/file/FileIO.h>
#include <core/file/FileSystem.h>
#include <core/util/String.h>
#include <framework/asset/JsonLines.h>
#include <framework/project/ExportPreset.h>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace sky::asset_tool {

    namespace {

        bool IsSafeLogicalSubPath(std::string_view path)
        {
            std::string normalized;
            return !path.empty() && NormalizeLogicalPath(path, normalized) && normalized == path;
        }

        bool ParseJsonFile(const std::filesystem::path &path, rapidjson::Document &out, std::string &error)
        {
            std::string text;
            if (!ReadString(FilePath(path), text)) {
                error = "failed to read JSON file: " + path.string();
                return false;
            }
            out.Parse(text.data(), text.size());
            if (out.HasParseError()) {
                error = "invalid JSON in file: " + path.string();
                return false;
            }
            return true;
        }

        std::string ReadResourceOwner(const rapidjson::Document &doc)
        {
            if (doc.IsObject() && doc.HasMember("resources") && doc["resources"].IsObject() && doc["resources"].HasMember("owner") &&
                doc["resources"]["owner"].IsString()) {
                return std::string(doc["resources"]["owner"].GetString(), doc["resources"]["owner"].GetStringLength());
            }
            return {};
        }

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
                                 std::filesystem::path       &outSkyprojPath,
                                 std::string                 &error)
        {
            outProjectDir.clear();
            outSkyprojPath.clear();
            if (projectArg.empty()) {
                return true;
            }
            std::error_code ec;
            if (std::filesystem::is_regular_file(projectArg, ec)) {
                if (projectArg.extension() != ".skyproj") {
                    error = "project path must be a directory or .skyproj file: " + projectArg.string();
                    return false;
                }
                if (!CanonicalizePath(projectArg, outSkyprojPath, error)) {
                    return false;
                }
                outProjectDir = outSkyprojPath.parent_path();
                return true;
            }
            if (!std::filesystem::is_directory(projectArg, ec)) {
                error = "project directory does not exist: " + projectArg.string();
                return false;
            }
            if (!CanonicalizePath(projectArg, outProjectDir, error)) {
                return false;
            }
            std::filesystem::path found;
            if (FindPrimarySkyproj(outProjectDir, found)) {
                if (!CanonicalizePath(found, outSkyprojPath, error)) {
                    return false;
                }
            }
            return true;
        }

        bool LoadActiveModulesManifest(const std::filesystem::path     &manifestPath,
                                       bool                             requireModulesKey,
                                       std::unordered_set<std::string> &outActiveModules,
                                       std::string                     &error)
        {
            rapidjson::Document doc;
            if (!ParseJsonFile(manifestPath, doc, error)) {
                return false;
            }
            if (!doc.IsObject()) {
                error = "module manifest root must be a JSON object: " + manifestPath.string();
                return false;
            }
            if (!doc.HasMember("modules")) {
                if (requireModulesKey) {
                    error = "module manifest missing 'modules' array: " + manifestPath.string();
                    return false;
                }
                return true;
            }
            if (!doc["modules"].IsArray()) {
                error = "module manifest 'modules' must be an array: " + manifestPath.string();
                return false;
            }
            for (const auto &entry : doc["modules"].GetArray()) {
                if (!entry.IsObject() || !entry.HasMember("name") || !entry["name"].IsString() || entry["name"].GetStringLength() == 0u) {
                    error = "invalid module entry in manifest: " + manifestPath.string();
                    return false;
                }
                const std::string_view name(entry["name"].GetString(), entry["name"].GetStringLength());
                if (name.find('\0') != std::string_view::npos) {
                    error = "module name contains NUL byte in manifest: " + manifestPath.string();
                    return false;
                }
                outActiveModules.emplace(name);
            }
            return true;
        }

        std::vector<std::string> PlatformFallbackShaderTargets(std::string_view platform)
        {
            const std::string lower = ToLowerAscii(platform);
            if (lower == "macos" || lower == "ios") {
                return {"metal"};
            }
            if (lower == "windows") {
                return {"vulkan", "d3d12"};
            }
            if (lower == "linux" || lower == "android" || lower == "harmonyos") {
                return {"vulkan"};
            }
            return {};
        }

    } // namespace

    bool CollectProjectResourceConfigs(const std::filesystem::path       &engineDir,
                                       const std::filesystem::path       &projectDir,
                                       const ProjectDescriptor           *descriptor,
                                       const std::filesystem::path       &modulesManifestOverride,
                                       std::vector<LoadedResourceConfig> &outConfigs,
                                       std::string                       &error)
    {
        outConfigs.clear();
        error.clear();
        if (engineDir.empty()) {
            error = "engine directory is required for resource discovery";
            return false;
        }
        std::error_code dirEc;
        if (!std::filesystem::is_directory(engineDir, dirEc)) {
            error = "engine directory does not exist: " + engineDir.string();
            return false;
        }

        std::filesystem::path canonicalEngine;
        if (!CanonicalizePath(engineDir, canonicalEngine, error)) {
            return false;
        }
        std::filesystem::path canonicalProject;
        if (!projectDir.empty() && !CanonicalizePath(projectDir, canonicalProject, error)) {
            return false;
        }

        std::unordered_map<std::string, std::filesystem::path> owners;
        std::error_code                                        ec;

        const auto registerConfig = [&](const std::filesystem::path &rawPath, rapidjson::Document doc) -> bool {
            if (!doc.IsObject() || !doc.HasMember("resources") || !doc["resources"].IsObject()) {
                error = "invalid resources config: " + rawPath.string();
                return false;
            }
            std::filesystem::path canonPath;
            if (!CanonicalizePath(rawPath, canonPath, error)) {
                return false;
            }
            const std::string owner = ReadResourceOwner(doc);
            if (owner.empty()) {
                error = "missing resources.owner in config: " + canonPath.string();
                return false;
            }
            const auto it = owners.find(owner);
            if (it != owners.end()) {
                if (it->second == canonPath) {
                    return true;
                }
                error = "Duplicate project resource owner: " + owner;
                return false;
            }
            owners.emplace(owner, canonPath);
            outConfigs.push_back({std::move(canonPath), std::move(doc)});
            return true;
        };

        const auto findPluginDescriptor = [&](const std::string &name, std::filesystem::path &outPath) -> bool {
            std::vector<std::filesystem::path> matches;
            std::vector<std::filesystem::path> bases;
            if (!canonicalProject.empty()) {
                bases.push_back(canonicalProject);
            }
            if (canonicalProject != canonicalEngine) {
                bases.push_back(canonicalEngine);
            }
            for (const auto &base : bases) {
                const auto candidate = base / "plugins" / name / "plugin.json";
                ec.clear();
                if (std::filesystem::is_regular_file(candidate, ec)) {
                    std::filesystem::path resolved;
                    if (!CanonicalizePath(candidate, resolved, error)) {
                        return false;
                    }
                    if (std::find(matches.begin(), matches.end(), resolved) == matches.end()) {
                        matches.push_back(std::move(resolved));
                    }
                }
            }
            if (matches.size() != 1u) {
                return false;
            }
            outPath = std::move(matches.front());
            return true;
        };

        // (a) Sorted built-in <engine>/engine/*/resources.json.
        const auto engineSubDir = canonicalEngine / "engine";
        ec.clear();
        if (std::filesystem::is_directory(engineSubDir, ec)) {
            std::vector<std::filesystem::path> found;
            for (std::filesystem::directory_iterator it(engineSubDir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code fileEc;
                const auto      candidate = it->path() / "resources.json";
                if (std::filesystem::is_regular_file(candidate, fileEc)) {
                    std::filesystem::path resolved;
                    if (!CanonicalizePath(candidate, resolved, error)) {
                        return false;
                    }
                    found.push_back(std::move(resolved));
                }
            }
            if (ec) {
                error = "failed scanning engine resources directory '" + engineSubDir.string() + "': " + ec.message();
                return false;
            }
            std::sort(found.begin(), found.end(),
                      [](const std::filesystem::path &a, const std::filesystem::path &b) { return a.generic_string() < b.generic_string(); });
            for (const auto &cfgPath : found) {
                rapidjson::Document doc;
                if (!ParseJsonFile(cfgPath, doc, error) || !registerConfig(cfgPath, std::move(doc))) {
                    return false;
                }
            }
        }

        // (b) ProjectDescriptor plugins (honoring enabled:false) and resourceModules.
        std::unordered_set<std::string> disabledPlugins;
        if (descriptor != nullptr) {
            for (const auto &disabled : descriptor->DisabledPlugins()) {
                disabledPlugins.insert(disabled);
            }
            for (const auto &name : descriptor->EnabledPlugins()) {
                if (!IsSafeLogicalSubPath(name) || name.find('/') != std::string::npos) {
                    error = "Invalid project plugin name: " + name;
                    return false;
                }
                std::filesystem::path pluginPath;
                if (!findPluginDescriptor(name, pluginPath)) {
                    if (error.empty()) {
                        error = "Missing or ambiguous project plugin description: " + name;
                    }
                    return false;
                }
                rapidjson::Document pluginDoc;
                if (!ParseJsonFile(pluginPath, pluginDoc, error)) {
                    return false;
                }
                if (pluginDoc.IsObject() && pluginDoc.HasMember("resources")) {
                    if (!registerConfig(pluginPath, std::move(pluginDoc))) {
                        return false;
                    }
                }
            }
            for (const auto &rel : descriptor->resourceModules) {
                if (canonicalProject.empty()) {
                    error = "resourceModules requires a project directory";
                    return false;
                }
                if (!IsSafeLogicalSubPath(rel)) {
                    error = "Invalid project resource descriptor: " + rel;
                    return false;
                }
                const auto candidate = canonicalProject / rel;
                if (!IsPathWithinRoot(candidate, canonicalProject, true)) {
                    error = "Missing project resource descriptor: " + rel;
                    return false;
                }
                std::filesystem::path resolved;
                if (!CanonicalizePath(candidate, resolved, error)) {
                    return false;
                }
                rapidjson::Document modDoc;
                if (!ParseJsonFile(resolved, modDoc, error) || !registerConfig(resolved, std::move(modDoc))) {
                    return false;
                }
            }
        }

        // (c) Active module manifest matched against <engine>/plugins/**/plugin.json targets.
        std::filesystem::path activeManifestPath;
        bool                  requireModulesKey = false;
        if (!modulesManifestOverride.empty()) {
            ec.clear();
            if (!std::filesystem::is_regular_file(modulesManifestOverride, ec)) {
                error = "modules manifest not found: " + modulesManifestOverride.string();
                return false;
            }
            activeManifestPath = modulesManifestOverride;
            requireModulesKey  = true;
        } else {
            const auto projectManifest = !canonicalProject.empty() ? (canonicalProject / "configs" / "modules_game.json") : std::filesystem::path{};
            const auto engineManifest  = canonicalEngine / "configs" / "modules_game.json";
            ec.clear();
            if (!projectManifest.empty() && std::filesystem::is_regular_file(projectManifest, ec)) {
                activeManifestPath = projectManifest;
            } else {
                ec.clear();
                if (std::filesystem::is_regular_file(engineManifest, ec)) {
                    activeManifestPath = engineManifest;
                }
            }
        }

        std::unordered_set<std::string> activeModules;
        if (!activeManifestPath.empty()) {
            if (!LoadActiveModulesManifest(activeManifestPath, requireModulesKey, activeModules, error)) {
                return false;
            }
        }

        const auto enginePluginsRoot = canonicalEngine / "plugins";
        ec.clear();
        if (!activeModules.empty() && std::filesystem::is_directory(enginePluginsRoot, ec)) {
            std::vector<std::filesystem::path> pluginFiles;
            for (std::filesystem::recursive_directory_iterator it(enginePluginsRoot, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code entryEc;
                if (it->is_directory(entryEc)) {
                    if (it.depth() >= 2) {
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (it.depth() <= 2 && it->is_regular_file(entryEc) && it->path().filename() == "plugin.json") {
                    std::filesystem::path resolved;
                    if (!CanonicalizePath(it->path(), resolved, error)) {
                        return false;
                    }
                    pluginFiles.push_back(std::move(resolved));
                }
            }
            if (ec) {
                error = "failed scanning engine plugins directory '" + enginePluginsRoot.string() + "': " + ec.message();
                return false;
            }
            std::sort(pluginFiles.begin(), pluginFiles.end(),
                      [](const std::filesystem::path &a, const std::filesystem::path &b) { return a.generic_string() < b.generic_string(); });
            for (const auto &pluginPath : pluginFiles) {
                rapidjson::Document pluginDoc;
                if (!ParseJsonFile(pluginPath, pluginDoc, error)) {
                    return false;
                }
                if (!pluginDoc.IsObject() || !pluginDoc.HasMember("resources")) {
                    continue;
                }
                if (!pluginDoc["resources"].IsObject()) {
                    error = "invalid resources object in plugin descriptor: " + pluginPath.string();
                    return false;
                }
                const std::string owner   = ReadResourceOwner(pluginDoc);
                const std::string dirName = pluginPath.parent_path().filename().string();
                const std::string relDir  = pluginPath.parent_path().lexically_relative(enginePluginsRoot).generic_string();
                if (disabledPlugins.contains(dirName) || (!relDir.empty() && disabledPlugins.contains(relDir)) ||
                    (!owner.empty() && disabledPlugins.contains(owner))) {
                    continue;
                }
                if (!owner.empty() && owners.contains(owner)) {
                    continue;
                }
                if (!pluginDoc.HasMember("targets")) {
                    continue;
                }
                if (!pluginDoc["targets"].IsArray()) {
                    error = "invalid 'targets' array in plugin descriptor: " + pluginPath.string();
                    return false;
                }
                bool matchesActiveModule = false;
                for (const auto &targetEntry : pluginDoc["targets"].GetArray()) {
                    if (targetEntry.IsObject() && targetEntry.HasMember("name") && targetEntry["name"].IsString()) {
                        const std::string targetName(targetEntry["name"].GetString(), targetEntry["name"].GetStringLength());
                        if (activeModules.contains(targetName)) {
                            matchesActiveModule = true;
                            break;
                        }
                    }
                }
                if (matchesActiveModule) {
                    if (!registerConfig(pluginPath, std::move(pluginDoc))) {
                        return false;
                    }
                }
            }
        }

        // (d) Transitive resources.roots[].dependencies[] BFS over already-parsed docs.
        for (size_t i = 0; i < outConfigs.size(); ++i) {
            const auto &doc = outConfigs[i].doc;
            if (!doc.HasMember("resources") || !doc["resources"].IsObject()) {
                continue;
            }
            const auto &resources = doc["resources"];
            if (!resources.HasMember("roots")) {
                continue;
            }
            if (!resources["roots"].IsArray()) {
                error = "invalid resources.roots array in " + outConfigs[i].path.string();
                return false;
            }
            std::vector<std::string> deps;
            for (const auto &root : resources["roots"].GetArray()) {
                if (!root.IsObject() || !root.HasMember("dependencies")) {
                    continue;
                }
                if (!root["dependencies"].IsArray()) {
                    error = "invalid resources.roots[].dependencies in " + outConfigs[i].path.string();
                    return false;
                }
                for (const auto &depVal : root["dependencies"].GetArray()) {
                    if (!depVal.IsString()) {
                        error = "Invalid resource dependency in " + outConfigs[i].path.string();
                        return false;
                    }
                    deps.emplace_back(depVal.GetString(), depVal.GetStringLength());
                }
            }
            for (const auto &dep : deps) {
                if (!IsSafeLogicalSubPath(dep) || dep.find('/') != std::string::npos) {
                    error = "Invalid resource dependency in " + outConfigs[i].path.string();
                    return false;
                }
                if (owners.contains(dep)) {
                    continue;
                }
                std::filesystem::path depPath;
                if (!findPluginDescriptor(dep, depPath)) {
                    if (error.empty()) {
                        error = "Missing or ambiguous resource dependency: " + dep;
                    }
                    return false;
                }
                rapidjson::Document depDoc;
                if (!ParseJsonFile(depPath, depDoc, error)) {
                    return false;
                }
                if (ReadResourceOwner(depDoc) != dep) {
                    error = "Resource dependency owner mismatch: " + dep;
                    return false;
                }
                if (!registerConfig(depPath, std::move(depDoc))) {
                    return false;
                }
            }
        }

        // Reject cyclic module resource dependency graphs fail-closed.
        std::unordered_map<std::string, std::vector<std::string>> depGraph;
        for (const auto &cfg : outConfigs) {
            const std::string owner = ReadResourceOwner(cfg.doc);
            auto             &edges = depGraph[owner];
            if (!cfg.doc.HasMember("resources") || !cfg.doc["resources"].IsObject()) {
                continue;
            }
            const auto &resources = cfg.doc["resources"];
            if (!resources.HasMember("roots") || !resources["roots"].IsArray()) {
                continue;
            }
            for (const auto &root : resources["roots"].GetArray()) {
                if (!root.IsObject() || !root.HasMember("dependencies") || !root["dependencies"].IsArray()) {
                    continue;
                }
                for (const auto &depVal : root["dependencies"].GetArray()) {
                    if (depVal.IsString()) {
                        edges.emplace_back(depVal.GetString(), depVal.GetStringLength());
                    }
                }
            }
        }
        std::unordered_map<std::string, uint8_t> visitState; // 0=unvisited, 1=visiting, 2=done
        const auto hasCycle = [&](const auto &self, const std::string &node) -> bool {
            visitState[node] = 1u;
            const auto it    = depGraph.find(node);
            if (it != depGraph.end()) {
                for (const auto &next : it->second) {
                    const uint8_t st = visitState[next];
                    if (st == 1u) {
                        error = "Cyclic resource dependency involving: " + next;
                        return true;
                    }
                    if (st == 0u && self(self, next)) {
                        return true;
                    }
                }
            }
            visitState[node] = 2u;
            return false;
        };
        for (const auto &cfg : outConfigs) {
            const std::string owner = ReadResourceOwner(cfg.doc);
            if (visitState[owner] == 0u && hasCycle(hasCycle, owner)) {
                return false;
            }
        }
        return true;
    }

    bool ResolveEffectiveTargetAndShaders(const std::filesystem::path    &engineDir,
                                          const std::filesystem::path    &projectDir,
                                          const std::string              &requestedTarget,
                                          const std::string              &requestedPlatform,
                                          const std::string              &presetName,
                                          const std::vector<std::string> &explicitShaderTargets,
                                          ResolvedTargetAndShaders       &outResult,
                                          std::string                    &error)
    {
        outResult = {};
        error.clear();

        std::filesystem::path resolvedProjectDir;
        std::filesystem::path skyprojPath;
        if (!ResolveProjectInput(projectDir, resolvedProjectDir, skyprojPath, error)) {
            return false;
        }
        std::filesystem::path canonicalEngine;
        if (!engineDir.empty() && !CanonicalizePath(engineDir, canonicalEngine, error)) {
            return false;
        }

        const FileSystemPtr engineCfgFs =
            !canonicalEngine.empty() ? FileSystemPtr(new NativeFileSystem(FilePath(canonicalEngine / "configs"), true)) : FileSystemPtr{};
        const FileSystemPtr projectCfgFs =
            (!resolvedProjectDir.empty() && resolvedProjectDir != canonicalEngine)
                ? FileSystemPtr(new NativeFileSystem(FilePath(resolvedProjectDir / "configs"), true))
                : FileSystemPtr{};

        if (!outResult.cookConfig.LoadLayered(engineCfgFs, projectCfgFs, &error)) {
            return false;
        }

        ExportPreset preset;
        bool         hasPreset = false;
        if (!presetName.empty()) {
            if (resolvedProjectDir.empty()) {
                error = "--preset requires --project";
                return false;
            }
            ExportPresets loaded;
            if (!loaded.Load((resolvedProjectDir / "export_presets.json").string())) {
                error = "failed to load or validate export_presets.json";
                return false;
            }
            const auto *found = loaded.Find(presetName);
            if (found == nullptr) {
                error = "export preset not found: " + presetName;
                return false;
            }
            preset    = *found;
            hasPreset = true;
        }

        outResult.platform = !requestedPlatform.empty() ? ToLowerAscii(requestedPlatform)
                                                        : (hasPreset ? ToLowerAscii(preset.platform) : std::string{});

        std::string effectiveRequested = requestedTarget;
        if (effectiveRequested.empty() && hasPreset) {
            effectiveRequested = !preset.cookTarget.empty() ? preset.cookTarget : preset.platform;
        }
        if (effectiveRequested.empty()) {
            effectiveRequested = outResult.platform;
        }
        outResult.requestedTarget = effectiveRequested;

        if (!effectiveRequested.empty()) {
            const std::string canonical = outResult.cookConfig.ResolveCanonicalTarget(effectiveRequested);
            outResult.canonicalTarget   = !canonical.empty() ? canonical : effectiveRequested;
            outResult.isConcrete        = outResult.cookConfig.IsConcreteTarget(outResult.canonicalTarget);
        }

        if (outResult.platform.empty() && !outResult.canonicalTarget.empty()) {
            std::string                     cur = outResult.canonicalTarget;
            std::unordered_set<std::string> visited;
            while (!cur.empty() && visited.insert(cur).second) {
                const std::string lower = ToLowerAscii(cur);
                if (ParseShaderPlatformName(lower) != aurora::ShaderPlatform::UNKNOWN) {
                    outResult.platform = lower;
                    break;
                }
                const auto *targetDef = outResult.cookConfig.FindTarget(cur);
                cur                   = (targetDef != nullptr) ? targetDef->extends : std::string{};
            }
        }

        const ShaderTargetConfig shaderCfg =
            !outResult.canonicalTarget.empty() ? outResult.cookConfig.ResolveShaderConfig(outResult.canonicalTarget) : ShaderTargetConfig{};
        outResult.spirv = shaderCfg.spirv;

        if (!explicitShaderTargets.empty()) {
            outResult.shaderTargets = explicitShaderTargets;
        } else if (hasPreset && !preset.shaderTargets.empty()) {
            outResult.shaderTargets = preset.shaderTargets;
        } else if (!shaderCfg.targets.empty()) {
            outResult.shaderTargets = shaderCfg.targets;
        } else {
            outResult.shaderTargets = PlatformFallbackShaderTargets(outResult.platform);
        }
        return true;
    }

    int RunProjectQueryCommand(const ProjectQueryOptions &options)
    {
        if (options.engineDir.empty()) {
            std::fprintf(stderr, "AssetTool query requires --engine <dir>\n");
            return 1;
        }
        std::error_code engineEc;
        if (!std::filesystem::is_directory(options.engineDir, engineEc)) {
            std::fprintf(stderr, "AssetTool query failed: engine directory does not exist: %s\n", options.engineDir.string().c_str());
            return 1;
        }

        std::filesystem::path resolvedProjectDir;
        std::filesystem::path skyprojPath;
        std::string           error;
        if (!ResolveProjectInput(options.projectDir, resolvedProjectDir, skyprojPath, error)) {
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
        const auto writeStr = [&](const std::string &s) {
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

} // namespace sky::asset_tool
