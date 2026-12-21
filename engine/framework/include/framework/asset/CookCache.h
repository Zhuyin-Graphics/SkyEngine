//
// Created on 2026/12/14.
//

#pragma once

#include <core/file/FileSystem.h>
#include <core/util/Uuid.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sky {

    struct CookKeyInput {
        Uuid                                             sourceUuid;
        std::string                                      builderId;
        uint32_t                                         builderVersion      = 1;
        bool                                             isPlatformDependent = false;
        std::string                                      target;
        std::map<std::string, std::string>               effectiveSettings;
        std::span<const uint8_t>                         sourceBytes;
        std::vector<std::pair<std::string, std::string>> extraInputSha256;
        std::vector<std::pair<Uuid, std::string>>        directDepCookKeys;
    };

    struct CookStateEntry {
        Uuid              sourceUuid;
        std::string       cookKey;
        std::vector<Uuid> productUuids;
    };

    struct OrphanReclaimReport {
        uint32_t removedProductFiles = 0;
        uint32_t removedIndexEntries = 0;
        bool     succeeded           = true;
    };

    // Versioned SHA-256 incremental cook state (.cookstate) and orphan product GC.
    class CookCache {
    public:
        explicit CookCache(NativeFileSystemPtr workspaceRoot = {});

        void SetWorkspaceRoot(NativeFileSystemPtr workspaceRoot);

        static std::string Sha256Hex(std::span<const uint8_t> bytes);
        static std::string ComputeCookKey(const CookKeyInput &input);

        // Load/save per-(target, bundle) state at <workspace>/cache/cook_state/<target>__<bundle>_<hash>.cookstate.
        bool LoadState(const std::string &target, const std::string &bundle);
        bool SaveState(const std::string &target, const std::string &bundle) const;

        bool GetEntry(const std::string &target, const std::string &bundle, const Uuid &sourceUuid, CookStateEntry &out) const;
        void PutEntry(const std::string &target, const std::string &bundle, CookStateEntry entry);
        void RemoveEntry(const std::string &target, const std::string &bundle, const Uuid &sourceUuid);

        // Returns true when recorded cookKey matches and all recorded products pass fast SPRD v2 header checks.
        bool CanSkip(const std::string   &target,
                     const std::string   &bundle,
                     const Uuid          &sourceUuid,
                     const std::string   &cookKey,
                     const FileSystemPtr &destBundleFs) const;

        // Remove unreferenced <xx>/<uuid>.bin files and prune product.idx entries in destBundleFs.
        static OrphanReclaimReport ReclaimOrphanProducts(const FileSystemPtr &destBundleFs, const std::unordered_set<Uuid> &activeProductUuids);

    private:
        static std::string StateKey(const std::string &target, const std::string &bundle);
        static std::string SanitizeToken(std::string_view token);
        static FilePath    StateRelPath(const std::string &target, const std::string &bundle);
        static bool        VerifyProductFast(const FileSystemPtr &bundleFs, const Uuid &productUuid);
        static bool        SaveTextAtomic(const FileSystemPtr &fs, const FilePath &relPath, std::string_view content);

        mutable std::mutex                                                        mutex;
        NativeFileSystemPtr                                                       workspace;
        std::unordered_map<std::string, std::unordered_map<Uuid, CookStateEntry>> states;
    };

} // namespace sky
