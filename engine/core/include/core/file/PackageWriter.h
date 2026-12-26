//
// Deterministic C++ SKYPGK2 volume writer and unified package.meta generator.
//

#pragma once

#include <core/file/PackageFormat.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace sky {

    struct PackageWriteEntry {
        std::string           logicalPath;
        std::filesystem::path sourcePath;
        std::vector<uint8_t>  memoryBytes;
        bool                  useMemory = false;
    };

    struct PackageWriteGroup {
        std::string                    name;
        std::vector<PackageWriteEntry> entries;
    };

    struct PackageWriteOptions {
        std::filesystem::path          outputDir;
        std::string                    packageId;
        uint64_t                       volumeLimitBytes = 0;
        std::vector<PackageWriteGroup> groups;
    };

    struct PackageWriteVolumeInfo {
        std::string file;
        uint64_t    size    = 0;
        uint32_t    entries = 0;
    };

    struct PackageWriteGroupResult {
        std::string                         name;
        uint64_t                            packageId = 0;
        std::vector<PackageWriteVolumeInfo> volumes;
    };

    struct PackageWriteResult {
        bool                                 ok = false;
        std::string                          error;
        std::filesystem::path                manifestPath;
        std::vector<PackageWriteGroupResult> groups;
    };

    // Collects regular files under named subdirectories (rejecting symlinks and non-regular files).
    bool CollectDirectoryPackageEntries(const std::filesystem::path    &rootDir,
                                        const std::vector<std::string> &subDirs,
                                        std::vector<PackageWriteEntry> &outEntries,
                                        std::string                    &outError);

    // Removes package.meta, *.pkg, and retired legacy resource.meta/shader.meta manifests.
    bool RemoveStalePackages(const std::filesystem::path &outputDir, std::string *outError = nullptr);

    // Atomically writes deterministic SKYPGK2 .pkg volumes and unified package.meta.
    PackageWriteResult WritePackage(const PackageWriteOptions &options);

} // namespace sky
