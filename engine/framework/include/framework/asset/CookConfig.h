//
// Created by blues on 2026/10/2.
//

#pragma once

#include <core/file/FileSystem.h>
#include <framework/asset/AssetCommon.h>

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sky {

    class AssetBuilder;

    struct ShaderTargetConfig {
        std::vector<std::string> targets;
        std::string              spirv;
    };

    // Concrete or abstract cook target definition with acyclic extends inheritance and typed domain JSON blocks.
    struct CookTarget {
        std::string                        name;
        std::string                        extends;
        bool                               isAbstract = false;
        ShaderTargetConfig                 shader;
        std::map<std::string, std::string> domainJson; // lower(domain) -> JSON object text
    };

    // Unified cook target configuration loaded from engine + project `configs/cook_targets.jsonc`.
    class CookConfig {
    public:
        static constexpr const char *CONFIG_FILENAME = "cook_targets.jsonc";

        CookConfig() = default;

        // Parse a complete `cook_targets.jsonc` document transactionally (failed parses preserve prior state).
        bool Parse(std::string_view text, std::string *error = nullptr);

        // Deep-merge a project overlay `cook_targets.jsonc` on top of existing targets transactionally.
        bool MergeOverlay(std::string_view text, std::string *error = nullptr);

        // Load engine baseline `cook_targets.jsonc` (if present) and deep-merge optional project `cook_targets.jsonc`.
        bool LoadLayered(const FileSystemPtr &engineConfigs, const FileSystemPtr &projectConfigs, std::string *error = nullptr);

        // Validate every concrete target's domain JSON blocks against registered builders' reflected settings types.
        bool ValidateDomains(const std::vector<std::unique_ptr<AssetBuilder>> &builders, std::string &error) const;

        void SetActivePlatform(std::string platform)
        {
            activePlatform = std::move(platform);
        }
        const std::string &GetActivePlatform() const
        {
            return activePlatform;
        }

        const CookTarget *FindTarget(std::string_view name) const;
        std::string       ResolveCanonicalTarget(std::string_view name) const;
        bool              IsConcreteTarget(std::string_view name) const;

        // Effective shader target config after applying `extends` inheritance root->leaf.
        ShaderTargetConfig ResolveShaderConfig(std::string_view targetName) const;

        // Effective domain JSON object text after merging `extends` chain root->leaf for `domain`.
        bool ResolveMergedDomainJson(std::string_view targetName, std::string_view domain, std::string &outJson, std::string *error = nullptr) const;

        // Resolve primary target for an asset (`cook.targets[0]` else canonical activePlatform).
        std::string ResolveTarget(const std::string &assetCookJson) const;

        // Resolve all concrete targets to cook for an asset given optional requested target/platform.
        std::vector<std::string> GetTargets(const std::string &assetCookJson) const;
        std::vector<std::string> GetTargets(const std::string &assetCookJson, const std::string &targetOrPlatform) const;

        // Per-asset `cook.settings[target]` sparse scalar override map (canonicalized key lookup).
        std::map<std::string, std::string> GetTargetSettings(const std::string &assetCookJson, const std::string &target) const;

        // Per-asset `cook.settings[target]` raw JSON object text (preserves typed JSON values).
        bool GetTargetSettingsJson(const std::string &assetCookJson, const std::string &target, std::string &outJson) const;

        // Concrete cookable targets in sorted order.
        std::vector<std::string> GetConcreteTargets() const;

        bool Empty() const
        {
            return targets.empty();
        }

    private:
        std::string                                  activePlatform;
        std::map<std::string, CookTarget>            targets;      // canonical target name -> definition
        std::unordered_map<std::string, std::string> targetLookup; // lower(name) -> canonical name
    };

} // namespace sky
