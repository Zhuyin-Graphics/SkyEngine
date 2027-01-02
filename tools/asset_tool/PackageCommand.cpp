//
// C++ unified packager (`AssetTool pack`).
//

#include "PackageCommand.h"

#include "ToolCommon.h"
#include <core/file/FileIO.h>
#include <core/file/FileSystem.h>
#include <core/file/PackageWriter.h>
#include <core/logger/Logger.h>
#include <core/util/String.h>
#include <framework/asset/AssetCatalog.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetToolExtensions.h>
#include <framework/project/ExportPreset.h>
#include <framework/project/ProjectDescriptor.h>
#include <framework/project/ProjectResourceDiscovery.h>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <queue>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

static const char *TAG = "PackageCommand";

namespace sky {

    namespace {

        struct ResolvedPackageConfig {
            ProjectDescriptor     projectDesc;
            bool                  hasProject = false;
            ExportPreset          preset;
            bool                  hasPreset = false;
            std::string           platform;
            std::string           cookTarget;
            std::string           assetPackaging;
            std::string           shaderCachePackaging;
            uint64_t              volumeLimitBytes = 0;
            std::string           packageId;
            std::filesystem::path cookedDir;
        };

        std::filesystem::path StripWindowsExtendedPrefix(const std::filesystem::path &path)
        {
#if defined(_WIN32)
            const auto &native = path.native();
            if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) {
                return std::filesystem::path(L"\\\\" + native.substr(8));
            }
            if (native.rfind(L"\\\\?\\", 0) == 0) {
                return std::filesystem::path(native.substr(4));
            }
#endif
            return path;
        }

        bool IsLexicallyStrictlyInsidePath(const std::filesystem::path &candidate, const std::filesystem::path &container)
        {
            const auto rel = StripWindowsExtendedPrefix(candidate).lexically_relative(StripWindowsExtendedPrefix(container));
            if (rel.empty() || rel.is_absolute()) {
                return false;
            }
            const std::string relStr = rel.generic_string();
            return relStr != "." && relStr != ".." && !relStr.starts_with("../");
        }

        bool HasSymlinkAlongRelativePath(const std::filesystem::path &root, std::string_view logicalRel, std::string &error)
        {
            std::filesystem::path cur   = StripWindowsExtendedPrefix(root);
            size_t                start = 0;
            while (start < logicalRel.size()) {
                const size_t           end     = logicalRel.find('/', start);
                const std::string_view segment = (end == std::string_view::npos) ? logicalRel.substr(start) : logicalRel.substr(start, end - start);
                cur /= std::filesystem::path(segment);
                std::error_code ec;
                const auto      st = std::filesystem::symlink_status(ToNativeFsPath(cur), ec);
                if (ec) {
                    if (ec == std::errc::no_such_file_or_directory) {
                        return false;
                    }
                    error = "failed to inspect plugin license path '" + cur.string() + "': " + ec.message();
                    return true;
                }
                if (st.type() == std::filesystem::file_type::not_found) {
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    error = "plugin license source must not be or traverse a symlink: " + cur.string();
                    return true;
                }
                if (end == std::string_view::npos) {
                    break;
                }
                start = end + 1u;
            }
            return false;
        }

        bool CollectPluginLicenseEntries(const std::filesystem::path              &engineDir,
                                         const std::filesystem::path              &projectDir,
                                         const ProjectDescriptor                  *descriptor,
                                         std::map<std::string, PackageWriteEntry> &outEntries,
                                         std::string                              &error)
        {
            std::unordered_set<std::string> disabledPlugins;
            if (descriptor != nullptr) {
                for (const auto &disabled : descriptor->DisabledPlugins()) {
                    disabledPlugins.insert(disabled);
                }
            }

            std::vector<std::filesystem::path> pluginRoots;
            const auto                         addPluginRoot = [&](const std::filesystem::path &base) {
                if (base.empty()) {
                    return;
                }
                const auto      root = base / "plugins";
                std::error_code ec;
                if (!std::filesystem::is_directory(ToNativeFsPath(root), ec)) {
                    return;
                }
                const auto canon = std::filesystem::weakly_canonical(root, ec);
                if (ec) {
                    return;
                }
                if (std::find(pluginRoots.begin(), pluginRoots.end(), canon) == pluginRoots.end()) {
                    pluginRoots.push_back(canon);
                }
            };
            addPluginRoot(engineDir);
            addPluginRoot(projectDir);

            struct DiscoveredPluginJson {
                std::filesystem::path jsonPath;
                std::filesystem::path pluginsRoot;
            };
            std::vector<DiscoveredPluginJson> pluginFiles;
            std::unordered_set<std::string>   seenPluginJson;
            for (const auto &pluginsRoot : pluginRoots) {
                std::error_code ec;
                for (std::filesystem::recursive_directory_iterator it(ToNativeFsPath(pluginsRoot), ec), end; !ec && it != end; it.increment(ec)) {
                    std::error_code entryEc;
                    if (it->is_directory(entryEc)) {
                        if (it.depth() >= 2) {
                            it.disable_recursion_pending();
                        }
                        continue;
                    }
                    if (it.depth() <= 2 && it->is_regular_file(entryEc) && it->path().filename() == "plugin.json") {
                        const auto canonJson = std::filesystem::weakly_canonical(it->path(), entryEc);
                        if (entryEc) {
                            error = "failed to resolve plugin descriptor '" + it->path().string() + "': " + entryEc.message();
                            return false;
                        }
                        const std::string key = StripWindowsExtendedPrefix(canonJson).generic_string();
                        if (seenPluginJson.insert(key).second) {
                            pluginFiles.push_back({canonJson, pluginsRoot});
                        }
                    }
                }
                if (ec) {
                    error = "failed scanning plugins directory '" + pluginsRoot.string() + "': " + ec.message();
                    return false;
                }
            }

            std::sort(pluginFiles.begin(), pluginFiles.end(), [](const DiscoveredPluginJson &a, const DiscoveredPluginJson &b) {
                return StripWindowsExtendedPrefix(a.jsonPath).generic_string() < StripWindowsExtendedPrefix(b.jsonPath).generic_string();
            });

            std::unordered_map<std::string, std::pair<std::string, std::filesystem::path>> stagedByLower;
            for (const auto &item : pluginFiles) {
                rapidjson::Document doc;
                if (!asset_tool::ParseJsonFile(item.jsonPath, doc, error)) {
                    return false;
                }
                if (!doc.IsObject()) {
                    error = "plugin.json root must be a JSON object: " + item.jsonPath.string();
                    return false;
                }

                const auto        pluginDir = item.jsonPath.parent_path();
                const std::string dirName   = pluginDir.filename().string();
                const std::string relDir =
                    StripWindowsExtendedPrefix(pluginDir).lexically_relative(StripWindowsExtendedPrefix(item.pluginsRoot)).generic_string();
                std::string owner;
                if (doc.HasMember("resources") && doc["resources"].IsObject() && doc["resources"].HasMember("owner") &&
                    doc["resources"]["owner"].IsString()) {
                    owner.assign(doc["resources"]["owner"].GetString(), doc["resources"]["owner"].GetStringLength());
                }
                std::string pluginName;
                if (doc.HasMember("name") && doc["name"].IsString()) {
                    pluginName.assign(doc["name"].GetString(), doc["name"].GetStringLength());
                }
                if (disabledPlugins.contains(dirName) || (!relDir.empty() && disabledPlugins.contains(relDir)) ||
                    (!owner.empty() && disabledPlugins.contains(owner)) || (!pluginName.empty() && disabledPlugins.contains(pluginName))) {
                    continue;
                }

                if (!doc.HasMember("licenses")) {
                    continue;
                }
                if (!doc["licenses"].IsArray()) {
                    error = "plugin.json 'licenses' must be an array: " + item.jsonPath.string();
                    return false;
                }

                std::error_code ec;
                const auto      canonicalPluginDir = std::filesystem::canonical(ToNativeFsPath(pluginDir), ec);
                if (ec) {
                    error = "failed to resolve plugin directory '" + pluginDir.string() + "': " + ec.message();
                    return false;
                }

                for (const auto &licVal : doc["licenses"].GetArray()) {
                    if (!licVal.IsObject() || !licVal.HasMember("source") || !licVal["source"].IsString() || !licVal.HasMember("target") ||
                        !licVal["target"].IsString()) {
                        error = "malformed plugin license entry in: " + item.jsonPath.string();
                        return false;
                    }
                    const std::string_view rawSource(licVal["source"].GetString(), licVal["source"].GetStringLength());
                    const std::string_view rawTarget(licVal["target"].GetString(), licVal["target"].GetStringLength());
                    if (rawSource.empty() || rawTarget.empty() || rawSource.find('\0') != std::string_view::npos ||
                        rawTarget.find('\0') != std::string_view::npos) {
                        error = "empty or invalid plugin license source/target in: " + item.jsonPath.string();
                        return false;
                    }
                    std::string normSource;
                    std::string normTarget;
                    if (!NormalizeLogicalPath(rawSource, normSource) || normSource != rawSource || !NormalizeLogicalPath(rawTarget, normTarget) ||
                        normTarget != rawTarget) {
                        error = "invalid or escaping plugin license path in: " + item.jsonPath.string();
                        return false;
                    }
                    if (HasSymlinkAlongRelativePath(canonicalPluginDir, normSource, error)) {
                        return false;
                    }
                    const auto sourceFile = StripWindowsExtendedPrefix(canonicalPluginDir) / normSource;
                    ec.clear();
                    const auto st = std::filesystem::symlink_status(ToNativeFsPath(sourceFile), ec);
                    if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
                        error = "missing or symlinked plugin license source '" + normSource + "' in: " + item.jsonPath.string();
                        return false;
                    }
                    const auto canonicalSource = std::filesystem::canonical(ToNativeFsPath(sourceFile), ec);
                    if (ec || !IsLexicallyStrictlyInsidePath(canonicalSource, canonicalPluginDir)) {
                        error = "plugin license source escapes plugin directory '" + normSource + "' in: " + item.jsonPath.string();
                        return false;
                    }

                    const std::string logicalTarget = "configs/licenses/" + normTarget;
                    const std::string lowerTarget   = ToLowerAscii(logicalTarget);
                    const auto        existingIt    = stagedByLower.find(lowerTarget);
                    if (existingIt != stagedByLower.end()) {
                        if (StripWindowsExtendedPrefix(existingIt->second.second) != StripWindowsExtendedPrefix(canonicalSource)) {
                            error = "conflicting duplicate plugin license target '" + logicalTarget + "' declared in: " + item.jsonPath.string();
                            return false;
                        }
                        continue;
                    }
                    stagedByLower.emplace(lowerTarget, std::make_pair(logicalTarget, canonicalSource));
                    outEntries[logicalTarget] = PackageWriteEntry{logicalTarget, StripWindowsExtendedPrefix(canonicalSource), {}};
                }
            }
            return true;
        }

        bool SanitizeModulesGameJson(const std::string &inputJson,
                                     bool               development,
                                     const std::string &defaultScene,
                                     std::string       &outJson,
                                     std::string       &error)
        {
            rapidjson::Document doc;
            doc.Parse(inputJson.c_str(), inputJson.size());
            if (doc.HasParseError() || !doc.IsObject()) {
                error = "invalid JSON in modules_game.json";
                return false;
            }
            auto &alloc = doc.GetAllocator();

            if (!defaultScene.empty()) {
                if (!doc.HasMember("game") || !doc["game"].IsObject()) {
                    rapidjson::Value gameObj(rapidjson::kObjectType);
                    if (doc.HasMember("game")) {
                        doc["game"] = std::move(gameObj);
                    } else {
                        doc.AddMember("game", std::move(gameObj), alloc);
                    }
                }
                auto            &gameObj = doc["game"];
                rapidjson::Value sceneVal(defaultScene.c_str(), static_cast<rapidjson::SizeType>(defaultScene.size()), alloc);
                if (gameObj.HasMember("defaultScene")) {
                    gameObj["defaultScene"] = std::move(sceneVal);
                } else {
                    gameObj.AddMember("defaultScene", std::move(sceneVal), alloc);
                }
            }

            if (!development && doc.HasMember("modules") && doc["modules"].IsArray()) {
                rapidjson::Value filtered(rapidjson::kArrayType);
                for (auto &mod : doc["modules"].GetArray()) {
                    if (!mod.IsObject() || !mod.HasMember("name") || !mod["name"].IsString()) {
                        continue;
                    }
                    const std::string_view modName(mod["name"].GetString(), mod["name"].GetStringLength());
                    if (asset_tool::IsForbiddenShippingModule(modName)) {
                        continue;
                    }
                    for (const char *depKey : {"dependencies", "optionalDependencies"}) {
                        if (mod.HasMember(depKey) && mod[depKey].IsArray()) {
                            rapidjson::Value keptDeps(rapidjson::kArrayType);
                            for (auto &dep : mod[depKey].GetArray()) {
                                if (dep.IsString()) {
                                    const std::string_view depName(dep.GetString(), dep.GetStringLength());
                                    if (!asset_tool::IsForbiddenShippingModule(depName)) {
                                        rapidjson::Value copy;
                                        copy.CopyFrom(dep, alloc);
                                        keptDeps.PushBack(copy, alloc);
                                    }
                                }
                            }
                            mod[depKey] = std::move(keptDeps);
                        }
                    }
                    rapidjson::Value copy;
                    copy.CopyFrom(mod, alloc);
                    filtered.PushBack(copy, alloc);
                }
                doc["modules"] = std::move(filtered);
            }

            rapidjson::StringBuffer                          sb;
            rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(sb);
            writer.SetIndent(' ', 2);
            doc.Accept(writer);
            outJson.assign(sb.GetString(), sb.GetSize());
            outJson.push_back('\n');
            return true;
        }

        bool ScanTreeIntoEntryMap(const std::filesystem::path             &srcRoot,
                                  const std::string                       &logicalPrefix,
                                  bool                                     skipRequirementsJson,
                                  std::map<std::string, PackageWriteEntry> &outEntries,
                                  std::string                             &error)
        {
            std::error_code ec;
            if (!std::filesystem::exists(srcRoot, ec)) {
                return true;
            }
            if (!std::filesystem::is_directory(srcRoot, ec)) {
                error = "expected directory to collect: " + srcRoot.string();
                return false;
            }
            for (std::filesystem::recursive_directory_iterator it(srcRoot, ec), end; !ec && it != end; it.increment(ec)) {
                const auto current = it->path();
                const auto name    = current.filename().string();
                if (name == ".bulk_gen" || name.ends_with(".lock") || name.ends_with(".tmp")) {
                    std::error_code dirEc;
                    if (it->is_directory(dirEc)) {
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (skipRequirementsJson && name == "requirements.json") {
                    continue;
                }
                std::error_code stEc;
                const auto      st = std::filesystem::symlink_status(current, stEc);
                if (stEc) {
                    error = "failed to inspect '" + current.string() + "': " + stEc.message();
                    return false;
                }
                if (std::filesystem::is_symlink(st)) {
                    error = "runtime file must not be a symlink: " + current.string();
                    return false;
                }
                if (!std::filesystem::is_regular_file(st)) {
                    continue;
                }
                const auto relGeneric = current.lexically_relative(srcRoot).generic_string();
                std::string logical;
                if (!NormalizeLogicalPath(logicalPrefix + "/" + relGeneric, logical)) {
                    error = "non-canonical runtime path: " + relGeneric;
                    return false;
                }
                PackageWriteEntry entry;
                entry.logicalPath = logical;
                entry.sourcePath  = current;
                outEntries[logical] = std::move(entry);
            }
            if (ec) {
                error = "failed scanning directory '" + srcRoot.string() + "': " + ec.message();
                return false;
            }
            return true;
        }

        bool CollectConfigEntries(const std::filesystem::path              &engineDir,
                                  const std::filesystem::path              &projectDir,
                                  const ProjectDescriptor                  *descriptor,
                                  bool                                      development,
                                  const std::string                        &defaultScene,
                                  std::map<std::string, PackageWriteEntry> &outEntries,
                                  std::string                              &error)
        {
            if (engineDir.empty() && projectDir.empty()) {
                return true;
            }
            if (!engineDir.empty()) {
                if (!ScanTreeIntoEntryMap(engineDir / "configs", "configs", false, outEntries, error)) {
                    return false;
                }
            }
            if (!CollectPluginLicenseEntries(engineDir, projectDir, descriptor, outEntries, error)) {
                return false;
            }
            if (!projectDir.empty()) {
                if (!ScanTreeIntoEntryMap(projectDir / "configs", "configs", false, outEntries, error)) {
                    return false;
                }
            }
            if (!development) {
                for (auto it = outEntries.begin(); it != outEntries.end();) {
                    if (asset_tool::IsShippingDevOnlyConfig(it->first)) {
                        it = outEntries.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            const auto gameIt = outEntries.find("configs/modules_game.json");
            if (gameIt != outEntries.end()) {
                std::string rawJson;
                if (!ReadString(FilePath(gameIt->second.sourcePath), rawJson)) {
                    error = "cannot read modules_game.json";
                    return false;
                }
                std::string sanitized;
                if (!SanitizeModulesGameJson(rawJson, development, defaultScene, sanitized, error)) {
                    return false;
                }
                gameIt->second.sourcePath.clear();
                gameIt->second.memoryBytes.assign(sanitized.begin(), sanitized.end());
                gameIt->second.useMemory = true;
            }
            return true;
        }

        size_t MatchCatalogPrefix(const std::vector<AssetCatalogEntry> &allEntries,
                                  const std::string                    &normalizedPrefix,
                                  bool                                  includeExact,
                                  std::vector<Uuid>                    &outUuids)
        {
            const std::string prefix  = normalizedPrefix + "/";
            size_t            matched = 0;
            for (const auto &entry : allEntries) {
                if ((includeExact && entry.path == normalizedPrefix) || entry.path.starts_with(prefix)) {
                    outUuids.push_back(entry.uuid);
                    ++matched;
                }
            }
            return matched;
        }

        bool ResolveRootSpecInCatalog(const AssetCatalog                   &catalog,
                                      const std::vector<AssetCatalogEntry> &allEntries,
                                      const std::string                    &rawSpec,
                                      std::vector<Uuid>                    &outUuids,
                                      std::string                          &error)
        {
            if (rawSpec.empty()) {
                error = "empty asset root specification";
                return false;
            }
            if (Uuid parsedId; Uuid::TryParseCanonical(rawSpec, parsedId)) {
                AssetCatalogEntryView view;
                if (!parsedId || !catalog.FindUuid(parsedId, view)) {
                    error = "extraRoot UUID not found in cooked catalog.bin: " + rawSpec;
                    return false;
                }
                outUuids.push_back(parsedId);
                return true;
            }
            const bool  isPrefix = rawSpec.back() == '/' || rawSpec.back() == '\\';
            std::string normalized;
            if (!NormalizeLogicalPath(rawSpec, normalized)) {
                error = "invalid logical asset root path: " + rawSpec;
                return false;
            }
            if (isPrefix) {
                if (MatchCatalogPrefix(allEntries, normalized, false, outUuids) == 0u) {
                    error = "asset root prefix matched zero entries in catalog.bin: " + rawSpec;
                    return false;
                }
                return true;
            }
            const Uuid id = catalog.FindPath(normalized);
            if (!id) {
                error = "asset root path not found in cooked catalog.bin: " + normalized;
                return false;
            }
            outUuids.push_back(id);
            return true;
        }

        bool ComputeTransitiveClosure(const AssetCatalog       &catalog,
                                      const std::vector<Uuid>  &roots,
                                      std::unordered_set<Uuid> &outClosure,
                                      std::string              &error)
        {
            std::queue<Uuid> q;
            for (const auto &r : roots) {
                if (outClosure.insert(r).second) {
                    q.push(r);
                }
            }
            while (!q.empty()) {
                const Uuid cur = q.front();
                q.pop();
                if (outClosure.size() > 100000u) {
                    error = "package dependency closure exceeded 100000 products limit";
                    return false;
                }
                AssetCatalogEntryView view;
                if (!catalog.FindUuid(cur, view)) {
                    error = "dependency UUID missing from cooked catalog.bin: " + cur.ToString();
                    return false;
                }
                std::vector<AssetCatalogDep> deps;
                catalog.GetDependencies(cur, deps);
                for (const auto &dep : deps) {
                    if (dep.uuid && outClosure.insert(dep.uuid).second) {
                        q.push(dep.uuid);
                    }
                }
            }
            return true;
        }

        ProductStatus ResolvePackageSettings(const PackageCommandOptions &options, ResolvedPackageConfig &out)
        {
            std::string err;
            if (!LoadProjectAndPreset(options.projectDir, options.presetName, out.projectDesc, out.hasProject, out.preset, out.hasPreset, err)) {
                return asset_tool::Invalid(err);
            }
            ResolvedTargetAndShaders resolved;
            if (!ResolveEffectiveTargetAndShaders(options.engineDir, options.projectDir, options.cookTarget, options.platform, options.presetName,
                                                  {}, resolved, err, out.hasPreset ? &out.preset : nullptr)) {
                return asset_tool::Invalid(err);
            }
            out.platform   = !resolved.platform.empty() ? resolved.platform
                                                        : (!options.platform.empty() ? options.platform : (out.hasPreset ? out.preset.platform : std::string{}));
            out.cookTarget = resolved.canonicalTarget;
            out.assetPackaging = !options.assetPackaging.empty() ? options.assetPackaging
                                                                 : (out.hasPreset ? out.preset.assetPackaging : std::string("loose"));
            out.shaderCachePackaging = !options.shaderCachePackaging.empty()
                                           ? options.shaderCachePackaging
                                           : (out.hasPreset ? out.preset.shaderCachePackaging : std::string("embedded"));
            out.volumeLimitBytes = options.hasVolumeLimit ? options.volumeLimitBytes
                                                          : (out.hasPreset ? out.preset.assetPackagingVolumeBytes : 0u);
            out.packageId = !options.packageId.empty()
                                ? options.packageId
                                : (out.hasPreset && !out.preset.bundleId.empty()
                                       ? out.preset.bundleId
                                       : (out.hasProject && !out.projectDesc.id.empty()
                                              ? out.projectDesc.id
                                              : (out.hasProject && !out.projectDesc.name.empty() ? out.projectDesc.name : std::string("game"))));
            if (out.assetPackaging != "loose" && out.assetPackaging != "pkg") {
                return asset_tool::Invalid("invalid assetPackaging: " + out.assetPackaging);
            }
            if (out.shaderCachePackaging != "embedded" && out.shaderCachePackaging != "separate" && out.shaderCachePackaging != "none") {
                return asset_tool::Invalid("invalid shaderCachePackaging: " + out.shaderCachePackaging);
            }
            out.cookedDir = !options.cookedDir.empty()
                                ? options.cookedDir
                                : (!options.projectDir.empty() && !out.cookTarget.empty()
                                       ? (options.projectDir / "Intermediate" / "cooked" / out.cookTarget)
                                       : std::filesystem::path{});
            std::error_code ec;
            if (out.cookedDir.empty() || !std::filesystem::is_directory(out.cookedDir, ec)) {
                return asset_tool::Invalid("cooked target directory does not exist: " + out.cookedDir.string());
            }
            return {};
        }

        ProductStatus DiscoverSelectedWorlds(const PackageCommandOptions          &options,
                                             const ResolvedPackageConfig          &cfg,
                                             const PackageContributorRegistry     &contributors,
                                             const AssetCatalog                   &cookedCatalog,
                                             const std::vector<AssetCatalogEntry> &allCatalogEntries,
                                             std::vector<std::string>             &outWorlds,
                                             std::string                          &outCanonicalDefaultScene)
        {
            outWorlds = !options.worlds.empty() ? options.worlds : (cfg.hasPreset ? cfg.preset.worlds : std::vector<std::string>{});
            std::error_code              ec;
            constexpr std::string_view   sceneExt  = ".world";
            constexpr std::string_view   sceneType = "World";

            const std::string rawDefaultScene =
                !options.defaultScene.empty() ? options.defaultScene : (cfg.hasProject ? cfg.projectDesc.defaultScene : std::string{});
            std::string normalizedDefaultScene;
            if (!rawDefaultScene.empty()) {
                (void)NormalizeLogicalPath(rawDefaultScene, normalizedDefaultScene);
            }
            std::unordered_set<std::string> chunkOwnedWorlds;
            std::vector<std::string>        chunkPrefixes;
            std::vector<std::string>        chunkRootPrefixes;
            if (cfg.hasPreset) {
                for (const auto &chunk : cfg.preset.chunks) {
                    for (const auto &rootSpec : chunk.roots) {
                        if (rootSpec.empty()) {
                            continue;
                        }
                        Uuid id;
                        if (Uuid::TryParseCanonical(rootSpec, id)) {
                            AssetCatalogEntryView view;
                            if (id && cookedCatalog.FindUuid(id, view) && !view.path.empty()) {
                                std::string norm;
                                if (NormalizeLogicalPath(view.path, norm) && norm.ends_with(sceneExt) && norm != normalizedDefaultScene) {
                                    chunkOwnedWorlds.insert(std::move(norm));
                                }
                            }
                            continue;
                        }
                        const bool  isPrefix = rootSpec.back() == '/' || rootSpec.back() == '\\';
                        std::string norm;
                        if (!NormalizeLogicalPath(rootSpec, norm)) {
                            continue;
                        }
                        if (isPrefix) {
                            chunkRootPrefixes.push_back(std::move(norm));
                        } else if (norm.ends_with(sceneExt) && norm != normalizedDefaultScene) {
                            chunkOwnedWorlds.insert(std::move(norm));
                        }
                    }
                    for (const auto &rawPrefix : chunk.pathPrefixes) {
                        std::string_view trimmed(rawPrefix);
                        while (!trimmed.empty() && (trimmed.back() == '/' || trimmed.back() == '\\')) {
                            trimmed.remove_suffix(1);
                        }
                        std::string norm;
                        if (!trimmed.empty() && NormalizeLogicalPath(trimmed, norm)) {
                            chunkPrefixes.push_back(std::move(norm));
                        }
                    }
                }
            }

            const auto isChunkClaimedWorld = [&](const std::string &norm) {
                if (norm == normalizedDefaultScene) {
                    return false;
                }
                if (chunkOwnedWorlds.contains(norm)) {
                    return true;
                }
                for (const auto &prefix : chunkPrefixes) {
                    if (norm == prefix || norm.starts_with(prefix + "/")) {
                        return true;
                    }
                }
                for (const auto &prefix : chunkRootPrefixes) {
                    if (norm.starts_with(prefix + "/")) {
                        return true;
                    }
                }
                return false;
            };

            if (!outWorlds.empty()) {
                const auto          assetsDir = options.projectDir / "assets";
                const FileSystemPtr assetsFs =
                    !options.projectDir.empty() ? FileSystemPtr(new NativeFileSystem(FilePath(assetsDir), true)) : FileSystemPtr{};
                const auto canonicalAssets =
                    !options.projectDir.empty() ? std::filesystem::weakly_canonical(assetsDir, ec) : std::filesystem::path{};
                std::vector<std::string>        normalized;
                std::unordered_set<std::string> seen;
                for (const auto &raw : outWorlds) {
                    std::string norm;
                    if (!NormalizeLogicalPath(raw, norm) || !norm.ends_with(sceneExt)) {
                        return asset_tool::Invalid("invalid world selection path: " + raw);
                    }
                    if (!options.projectDir.empty()) {
                        const auto worldFile = assetsDir / norm;
                        if (!asset_tool::IsPathWithinRoot(worldFile, canonicalAssets, true)) {
                            return asset_tool::Invalid("selected world does not exist or escapes assets root: " + norm);
                        }
                        if (contributors.IsAuxiliarySourcePath(assetsFs, norm)) {
                            return asset_tool::Invalid("auxiliary scene layer/prefab/payload cannot be selected as a primary World: " + norm);
                        }
                    } else if (contributors.IsAuxiliarySourcePath({}, norm)) {
                        return asset_tool::Invalid("auxiliary scene layer/prefab/payload cannot be selected as a primary World: " + norm);
                    }
                    if (seen.insert(norm).second) {
                        normalized.push_back(std::move(norm));
                    }
                }
                outWorlds = std::move(normalized);
            } else if (!options.projectDir.empty()) {
                const auto assetsDir = options.projectDir / "assets";
                if (std::filesystem::is_directory(ToNativeFsPath(assetsDir), ec)) {
                    const FileSystemPtr assetsFs        = new NativeFileSystem(FilePath(assetsDir), true);
                    const auto          canonicalAssets = std::filesystem::weakly_canonical(assetsDir, ec);
                    for (std::filesystem::recursive_directory_iterator it(ToNativeFsPath(assetsDir), ec), end; !ec && it != end; it.increment(ec)) {
                        const auto p = it->path();
                        if (p.extension().string() != sceneExt) {
                            continue;
                        }
                        if (!asset_tool::IsPathWithinRoot(p, canonicalAssets)) {
                            return asset_tool::Invalid("world source escapes assets root: " + p.string());
                        }
                        std::string norm;
                        if (!NormalizeLogicalPath(
                                StripWindowsExtendedPrefix(p).lexically_relative(StripWindowsExtendedPrefix(assetsDir)).generic_string(), norm)) {
                            return asset_tool::Invalid("non-canonical world path: " + p.string());
                        }
                        if (!contributors.IsAuxiliarySourcePath(assetsFs, norm) && !isChunkClaimedWorld(norm)) {
                            outWorlds.push_back(std::move(norm));
                        }
                    }
                    std::sort(outWorlds.begin(), outWorlds.end());
                }
            } else {
                for (const auto &entry : allCatalogEntries) {
                    std::string norm;
                    if (entry.type == sceneType && !entry.path.empty() && NormalizeLogicalPath(entry.path, norm) &&
                        !contributors.IsAuxiliarySourcePath({}, norm) && !isChunkClaimedWorld(norm)) {
                        outWorlds.push_back(std::move(norm));
                    }
                }
                std::sort(outWorlds.begin(), outWorlds.end());
            }

            if (!rawDefaultScene.empty()) {
                if (!NormalizeLogicalPath(rawDefaultScene, outCanonicalDefaultScene) || !outCanonicalDefaultScene.ends_with(sceneExt)) {
                    return asset_tool::Invalid("invalid defaultScene in project descriptor: " + rawDefaultScene);
                }
                if (std::find(outWorlds.begin(), outWorlds.end(), outCanonicalDefaultScene) == outWorlds.end()) {
                    return asset_tool::Invalid("Default World must be selected for packaging: " + outCanonicalDefaultScene);
                }
            }
            return {};
        }

        ProductStatus ComputePackageClosureAndChunks(const PackageCommandOptions          &options,
                                                     const ResolvedPackageConfig          &cfg,
                                                     const AssetCatalog                   &cookedCatalog,
                                                     const std::vector<AssetCatalogEntry> &allCatalogEntries,
                                                     const std::vector<std::string>       &selectedWorldPaths,
                                                     std::unordered_map<Uuid, uint32_t>   &outUuidToChunkId)
        {
            std::vector<Uuid> baseRoots;
            std::string       err;
            for (const auto &wPath : selectedWorldPaths) {
                const Uuid id = cookedCatalog.FindPath(wPath);
                if (!id) {
                    return asset_tool::Invalid("World product missing from cooked catalog.bin: " + wPath);
                }
                AssetCatalogEntryView view;
                if (!cookedCatalog.FindUuid(id, view) || view.type != "World") {
                    return asset_tool::Invalid("World root path does not resolve to a World product: " + wPath);
                }
                baseRoots.push_back(id);
            }

            std::vector<std::string> allExtraRoots = cfg.hasPreset ? cfg.preset.extraRoots : std::vector<std::string>{};
            allExtraRoots.insert(allExtraRoots.end(), options.extraRoots.begin(), options.extraRoots.end());
            for (const auto &extra : allExtraRoots) {
                if (!ResolveRootSpecInCatalog(cookedCatalog, allCatalogEntries, extra, baseRoots, err)) {
                    return asset_tool::Invalid(err);
                }
            }

            std::unordered_set<Uuid> baseClosure;
            if (!ComputeTransitiveClosure(cookedCatalog, baseRoots, baseClosure, err)) {
                return asset_tool::Invalid(err);
            }

            const std::vector<ExportPresetChunkRule> &chunkRules = cfg.hasPreset ? cfg.preset.chunks : std::vector<ExportPresetChunkRule>{};
            std::vector<std::unordered_set<Uuid>>     chunkClosures(chunkRules.size());
            std::unordered_set<Uuid>                  allClosure = baseClosure;

            for (size_t i = 0; i < chunkRules.size(); ++i) {
                std::vector<Uuid> chunkRoots;
                for (const auto &rootSpec : chunkRules[i].roots) {
                    if (!ResolveRootSpecInCatalog(cookedCatalog, allCatalogEntries, rootSpec, chunkRoots, err)) {
                        return asset_tool::Invalid("chunk '" + chunkRules[i].name + "': " + err);
                    }
                }
                for (const auto &prefixRaw : chunkRules[i].pathPrefixes) {
                    std::string_view trimmed(prefixRaw);
                    while (!trimmed.empty() && (trimmed.back() == '/' || trimmed.back() == '\\')) {
                        trimmed.remove_suffix(1);
                    }
                    std::string norm;
                    if (trimmed.empty() || !NormalizeLogicalPath(trimmed, norm)) {
                        return asset_tool::Invalid("chunk '" + chunkRules[i].name + "' invalid pathPrefix: " + prefixRaw);
                    }
                    if (MatchCatalogPrefix(allCatalogEntries, norm, true, chunkRoots) == 0u) {
                        return asset_tool::Invalid("chunk '" + chunkRules[i].name + "' pathPrefix matched zero entries: " + prefixRaw);
                    }
                }
                if (!ComputeTransitiveClosure(cookedCatalog, chunkRoots, chunkClosures[i], err)) {
                    return asset_tool::Invalid("chunk '" + chunkRules[i].name + "': " + err);
                }
                allClosure.insert(chunkClosures[i].begin(), chunkClosures[i].end());
            }

            for (const auto &id : allClosure) {
                if (baseClosure.contains(id)) {
                    outUuidToChunkId[id] = 0u;
                    continue;
                }
                uint32_t ownerChunk = 0u;
                uint32_t owners     = 0u;
                for (size_t i = 0; i < chunkClosures.size(); ++i) {
                    if (chunkClosures[i].contains(id)) {
                        ownerChunk = static_cast<uint32_t>(i + 1u);
                        ++owners;
                    }
                }
                outUuidToChunkId[id] = (owners == 1u) ? ownerChunk : 0u;
            }
            return {};
        }

        bool IsLexicallyStrictlyInside(const std::filesystem::path &candidate, const std::filesystem::path &container)
        {
            const auto rel = candidate.lexically_relative(container);
            if (rel.empty() || rel.is_absolute()) {
                return false;
            }
            const std::string relStr = rel.generic_string();
            return relStr != "." && relStr != ".." && !relStr.starts_with("../");
        }

        // True when canonical `outer == inner` or `inner` resides strictly inside `outer`.
        bool PathAliasesOrContains(const std::filesystem::path &outer, const std::filesystem::path &inner)
        {
            if (outer.empty() || inner.empty()) {
                return false;
            }
            std::error_code ec;
            const auto      outerCanonical = std::filesystem::weakly_canonical(outer, ec);
            if (ec) {
                return true;
            }
            const auto innerCanonical = std::filesystem::weakly_canonical(inner, ec);
            if (ec) {
                return true;
            }
            return outerCanonical == innerCanonical || IsLexicallyStrictlyInside(innerCanonical, outerCanonical);
        }

        ProductStatus RemoveDirectoryChecked(const std::filesystem::path &dir, std::string_view label)
        {
            std::error_code ec;
            const auto      nativeDir = ToNativeFsPath(dir);
            if (!std::filesystem::exists(nativeDir, ec)) {
                return ec ? asset_tool::IoFail(std::string("failed to inspect ") + std::string(label) + ": " + ec.message()) : ProductStatus{};
            }
            // Clear read-only flags on copied artifacts before removal (required on Windows).
            for (std::filesystem::recursive_directory_iterator it(nativeDir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code permEc;
                std::filesystem::permissions(it->path(), std::filesystem::perms::owner_write, std::filesystem::perm_options::add, permEc);
            }
            ec.clear();
            std::filesystem::remove_all(nativeDir, ec);
            if (ec) {
                return asset_tool::IoFail(std::string("failed to clean ") + std::string(label) + ": " + ec.message());
            }
            return {};
        }

        ProductStatus MaterializeLooseEntries(const std::filesystem::path          &outDir,
                                              bool                                  hasConfigs,
                                              const std::vector<PackageWriteEntry> &entries)
        {
            std::error_code ec;
            if (hasConfigs) {
                if (const auto status = RemoveDirectoryChecked(outDir / "configs", "configs"); !status) {
                    return status;
                }
            }
            if (const auto status = RemoveDirectoryChecked(outDir / "products", "products"); !status) {
                return status;
            }
            std::filesystem::create_directories(ToNativeFsPath(outDir / "products"), ec);
            if (ec) {
                return asset_tool::IoFail("failed to create loose output directories: " + ec.message());
            }
            const FileSystemPtr outFs = new NativeFileSystem(FilePath(outDir));
            for (const auto &entry : entries) {
                const auto dst       = outDir / entry.logicalPath;
                const auto nativeDst = ToNativeFsPath(dst);
                ec.clear();
                std::filesystem::create_directories(ToNativeFsPath(dst.parent_path()), ec);
                if (ec) {
                    return asset_tool::IoFail("failed to create parent directory '" + dst.parent_path().string() + "': " + ec.message());
                }
                if (!entry.sourcePath.empty()) {
                    std::filesystem::copy_file(ToNativeFsPath(entry.sourcePath), nativeDst, std::filesystem::copy_options::overwrite_existing, ec);
                    if (ec) {
                        return asset_tool::IoFail("failed to copy '" + entry.sourcePath.string() + "': " + ec.message());
                    }
                    std::error_code permEc;
                    std::filesystem::permissions(nativeDst, std::filesystem::perms::owner_write, std::filesystem::perm_options::add, permEc);
                } else {
                    const FilePath rel(entry.logicalPath);
                    const FilePath tmp(entry.logicalPath + "." + Uuid::Create().ToString() + ".tmp");
                    if (!outFs->WriteFileExclusive(tmp, entry.memoryBytes) || !outFs->ReplaceFileAtomic(tmp, rel)) {
                        (void)outFs->RemoveFile(tmp);
                        return asset_tool::IoFail("failed to write runtime file: " + entry.logicalPath);
                    }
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
                return asset_tool::Invalid(outWritten.error);
            }
            return {};
        }

    } // namespace

    ProductStatus RunPackageCommand(const PackageCommandOptions &options)
    {
        if (options.outDir.empty()) {
            return asset_tool::Invalid("AssetTool pack requires --out <dir>");
        }

        ResolvedPackageConfig cfg;
        if (const auto status = ResolvePackageSettings(options, cfg); !status) {
            return status;
        }

        std::error_code aliasEc;
        const auto      outCanonical = std::filesystem::weakly_canonical(options.outDir, aliasEc);
        if (aliasEc) {
            return asset_tool::Invalid("failed to resolve --out path: " + aliasEc.message());
        }
        if (PathAliasesOrContains(outCanonical, options.projectDir) || PathAliasesOrContains(outCanonical, options.engineDir) ||
            PathAliasesOrContains(outCanonical, cfg.cookedDir) || PathAliasesOrContains(outCanonical, options.shadersDir)) {
            return asset_tool::Invalid("--out directory must not alias or contain --project, --engine, --cooked, or --shaders");
        }
        const bool insideProjectInputs =
            !options.projectDir.empty() && (PathAliasesOrContains(options.projectDir / "assets", outCanonical) ||
                                            PathAliasesOrContains(options.projectDir / "configs", outCanonical));
        const bool insideEngineInputs =
            !options.engineDir.empty() && (PathAliasesOrContains(options.engineDir / "assets", outCanonical) ||
                                           PathAliasesOrContains(options.engineDir / "configs", outCanonical));
        if (PathAliasesOrContains(cfg.cookedDir, outCanonical) || PathAliasesOrContains(options.shadersDir, outCanonical) ||
            insideProjectInputs || insideEngineInputs) {
            return asset_tool::Invalid("--out directory must not reside inside input directories (--cooked, --shaders, assets, or configs)");
        }

        const FileSystemPtr cookedFs = new NativeFileSystem(FilePath(cfg.cookedDir), true);
        AssetCatalog        cookedCatalog;
        bool                catalogExisted = false;
        if (!AssetCatalog::Load(cookedFs, cookedCatalog, &catalogExisted) || !catalogExisted) {
            return asset_tool::Invalid("missing or corrupt SCAT v2 catalog.bin in: " + cfg.cookedDir.string());
        }
        const auto allCatalogEntries = cookedCatalog.ToEntries();

        auto *contributors = PackageContributorRegistry::Get();
        if (!contributors->HasSourceExtensionHandler(".world")) {
            return asset_tool::Invalid("no package contributor registered for .world sources (ensure Content.Metadata is loaded)");
        }

        std::vector<std::string> selectedWorldPaths;
        std::string              canonicalDefaultScene;
        if (const auto status =
                DiscoverSelectedWorlds(options, cfg, *contributors, cookedCatalog, allCatalogEntries, selectedWorldPaths, canonicalDefaultScene);
            !status) {
            return status;
        }

        std::unordered_map<Uuid, uint32_t> uuidToChunkId;
        if (const auto status =
                ComputePackageClosureAndChunks(options, cfg, cookedCatalog, allCatalogEntries, selectedWorldPaths, uuidToChunkId);
            !status) {
            return status;
        }

        // Verify every closure product matches SCAT v2 metadata (including per-dependency flags) and optional decode.
        const std::string verifyBundleKey = "__pack_verify_cooked__";
        AssetManager::Get()->MountOrReplaceProductBundle(cookedFs, verifyBundleKey);

        std::vector<AssetCatalogEntry> prunedEntries;
        prunedEntries.reserve(uuidToChunkId.size());
        for (const auto &entry : allCatalogEntries) {
            const auto chunkIt = uuidToChunkId.find(entry.uuid);
            if (chunkIt == uuidToChunkId.end()) {
                continue;
            }
            if (const auto status = asset_tool::VerifyCatalogEntryAgainstProduct(entry, verifyBundleKey, options.verifyPayloads); !status) {
                return status;
            }
            AssetCatalogEntry updated = entry;
            updated.chunkId           = chunkIt->second;
            if (!options.development) {
                updated.cookKey.clear();
            }
            prunedEntries.push_back(std::move(updated));
        }

        const AssetCatalog   prunedCatalog = AssetCatalog::FromEntries(prunedEntries);
        std::vector<uint8_t> catalogBytes;
        if (!prunedCatalog.Serialize(catalogBytes)) {
            return asset_tool::IoFail("failed to serialize pruned products/catalog.bin");
        }

        std::string     err;
        std::error_code ec;
        bool            hasShaders = false;
        if (cfg.shaderCachePackaging != "none" && !options.shadersDir.empty()) {
            if (!std::filesystem::is_directory(ToNativeFsPath(options.shadersDir), ec)) {
                return asset_tool::Invalid("cooked shader directory does not exist: " + options.shadersDir.string());
            }
            if (!contributors->HasSubsystemHandler("products/shaders")) {
                return asset_tool::Invalid("no package contributor registered for subsystem 'products/shaders' (ensure Aurora.Metadata is loaded)");
            }
            const FileSystemPtr           shaderFs = new NativeFileSystem(FilePath(options.shadersDir), true);
            const PackageSubsystemContext subsystemCtx{"products/shaders", shaderFs, cfg.platform, true, !options.development};
            if (const auto status = contributors->ValidateSubsystem(subsystemCtx); !status) {
                return status;
            }
            hasShaders = true;
        }

        // Assemble unified entry list once (in-memory catalog/modules_game.json + direct source paths -> zero temp stage).
        std::map<std::string, PackageWriteEntry> entryMap;
        if (!CollectConfigEntries(options.engineDir, options.projectDir, cfg.hasProject ? &cfg.projectDesc : nullptr, options.development,
                                  canonicalDefaultScene, entryMap, err)) {
            return asset_tool::Invalid(err);
        }

        std::unordered_map<std::string, uint32_t> productPathToChunk;
        for (const auto &entry : prunedEntries) {
            const FilePath rel = ProductFilePath(entry.uuid);
            const auto     src = cfg.cookedDir / rel.GetStr();
            ec.clear();
            const auto st = std::filesystem::symlink_status(src, ec);
            if (ec || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
                return asset_tool::Invalid("missing or symlinked cooked product file: " + src.string());
            }
            std::string relLogical;
            if (!NormalizeLogicalPath(rel.GetStr(), relLogical)) {
                relLogical = rel.GetStr();
            }
            const std::string logical = "products/" + relLogical;
            entryMap[logical]         = PackageWriteEntry{logical, src, {}};
            productPathToChunk.emplace(logical, entry.chunkId);
        }
        entryMap["products/catalog.bin"] = PackageWriteEntry{"products/catalog.bin", {}, std::move(catalogBytes), true};

        if (hasShaders && !ScanTreeIntoEntryMap(options.shadersDir, "products/shaders", !options.development, entryMap, err)) {
            return asset_tool::Invalid(err);
        }

        std::vector<PackageWriteEntry> entries;
        entries.reserve(entryMap.size());
        for (auto &[_, entry] : entryMap) {
            entries.push_back(std::move(entry));
        }

        std::filesystem::create_directories(options.outDir, ec);
        if (ec) {
            return asset_tool::IoFail("failed to create output directory: " + ec.message());
        }

        const bool packPkg = !options.development && cfg.assetPackaging == "pkg";
        if (!packPkg) {
            const bool hasConfigs = !options.engineDir.empty() || !options.projectDir.empty();
            if (const auto status = MaterializeLooseEntries(options.outDir, hasConfigs, entries); !status) {
                return status;
            }
            if (!RemoveStalePackages(options.outDir, &err)) {
                return asset_tool::IoFail(err);
            }
            LOG_I(TAG, "staged loose package: %zu product(s) -> %s", prunedEntries.size(), options.outDir.string().c_str());
            return {};
        }

        const std::vector<ExportPresetChunkRule> &chunkRules = cfg.hasPreset ? cfg.preset.chunks : std::vector<ExportPresetChunkRule>{};
        PackageWriteResult                        written;
        if (const auto status = WriteGroupedPackage(options.outDir, cfg.packageId, cfg.volumeLimitBytes, cfg.shaderCachePackaging, chunkRules,
                                                    productPathToChunk, std::move(entries), written);
            !status) {
            return status;
        }

        // Remove any prior loose configs/products in options.outDir after SKYPGK2 commit succeeds.
        if (const auto st = RemoveDirectoryChecked(options.outDir / "configs", "stale loose configs"); !st) {
            return st;
        }
        if (const auto st = RemoveDirectoryChecked(options.outDir / "products", "stale loose products"); !st) {
            return st;
        }

        LOG_I(TAG, "packed %zu product(s) across %zu SKYPGK2 group(s) -> %s", prunedEntries.size(), written.groups.size(),
              written.manifestPath.string().c_str());
        return {};
    }

} // namespace sky
