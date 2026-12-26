//
// Created on 2026/10/05.
//

#pragma once

#include <core/environment/Singleton.h>

#include <cstdint>
#include <string>
#include <vector>

namespace sky {

    // Engine version used for project association / validation.
    inline constexpr const char *kEngineVersion = "0.1.0";

    // Preserves string/object representation, enabled flag, and unknown members across round-trips.
    struct ProjectEntryRef {
        std::string id;
        bool        enabled    = true;
        bool        fromObject = false;
        std::string extraJson;

        bool operator==(const ProjectEntryRef &) const = default;
    };

    // Project identity and runtime settings. Install identities belong to export presets.
    struct ProjectDescriptor {
        std::string                  id;
        std::string                  name;
        std::string                  engineVersion;
        std::string                  defaultScene;
        std::string                  rhi         = "vulkan"; // settings.rhi: preferred RHI backend (vulkan/metal/dx12)
        std::string                  versionName = "1.0";    // settings.versionName
        int                          versionCode = 1;        // settings.versionCode
        std::vector<ProjectEntryRef> modules;
        std::vector<ProjectEntryRef> plugins;
        std::vector<std::string>     resourceModules;
        std::string                  filePath; // the .skyproj path (runtime only, not serialized)

        std::string              Dir() const;        // project directory (parent of filePath)
        std::string              AssetsDir() const;  // <dir>/assets
        std::string              ConfigsDir() const; // <dir>/configs
        std::string              CacheDir() const;   // <dir>/cache
        std::vector<std::string> EnabledModules() const;
        std::vector<std::string> EnabledPlugins() const;
        std::vector<std::string> DisabledPlugins() const;

        bool Read(const std::string &skyprojPath);
        bool Write(const std::string &skyprojPath) const;

        // Project creation is implemented by the packaging CLI
        // (python/package_project.py create); the descriptor is written by it.
    };

    // Recent-projects list, persisted under the user config path. Runtime
    // counterpart of the old python `project_manager.ini`.
    class ProjectRegistry : public Singleton<ProjectRegistry> {
    public:
        void                            Load();
        void                            Save();
        void                            Add(const std::string &skyprojPath); // most-recent first, deduped
        void                            Remove(const std::string &skyprojPath);
        const std::vector<std::string> &Recent() const
        {
            return recent;
        }
        std::string FilePath() const;

    private:
        std::vector<std::string> recent; // .skyproj paths
    };

} // namespace sky
