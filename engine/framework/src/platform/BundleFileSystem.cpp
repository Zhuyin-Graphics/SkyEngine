//
// Builds the runtime bundle filesystem: read-only loose directory or SKYPGK2 package.meta volumes.
//

#include <framework/platform/BundleFileSystem.h>

#include <core/file/PackageFormat.h>
#include <core/logger/Logger.h>

#include <rapidjson/document.h>

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

static const char *TAG = "BundleFileSystem";

namespace sky {

    namespace {

        bool ParsePackageManifest(const FileSystemPtr &base, std::vector<PackageGroupSpec> &groups)
        {
            const auto metaFile = base->OpenFile(FilePath(PKG_META_FILENAME));
            std::string text;
            if (metaFile == nullptr || !metaFile->ReadString(text)) {
                LOG_E(TAG, "cannot read %s", PKG_META_FILENAME);
                return false;
            }

            rapidjson::Document document;
            document.Parse(text.c_str(), text.size());
            if (document.HasParseError() || !document.IsObject() || !document.HasMember("formatVersion") ||
                !document["formatVersion"].IsUint() || document["formatVersion"].GetUint() != PKG_FORMAT_VERSION ||
                !document.HasMember("packageId") || !document["packageId"].IsString() ||
                document["packageId"].GetStringLength() == 0 || !document.HasMember("groups") ||
                !document["groups"].IsArray()) {
                LOG_E(TAG, "invalid %s", PKG_META_FILENAME);
                return false;
            }

            const auto groupsArray = document["groups"].GetArray();
            if (groupsArray.Empty()) {
                LOG_E(TAG, "%s declares zero package groups", PKG_META_FILENAME);
                return false;
            }

            std::unordered_set<std::string> seenGroupNames;
            std::unordered_set<std::string> seenVolumeFiles;
            groups.reserve(groupsArray.Size());

            for (const auto &groupVal : groupsArray) {
                if (!groupVal.IsObject() || !groupVal.HasMember("name") || !groupVal["name"].IsString() ||
                    !groupVal.HasMember("packageId") || !groupVal["packageId"].IsString() ||
                    !groupVal.HasMember("volumeCount") || !groupVal["volumeCount"].IsUint() ||
                    !groupVal.HasMember("volumes") || !groupVal["volumes"].IsArray()) {
                    LOG_E(TAG, "invalid group entry in %s", PKG_META_FILENAME);
                    return false;
                }

                const std::string_view groupName(groupVal["name"].GetString(), groupVal["name"].GetStringLength());
                if (!IsValidPackageGroupName(groupName) || !seenGroupNames.emplace(groupName).second) {
                    LOG_E(TAG, "invalid or duplicate group name in %s", PKG_META_FILENAME);
                    return false;
                }

                PackageGroupSpec group;
                group.name           = std::string(groupName);
                group.checkPackageId = true;
                const std::string_view idHex(groupVal["packageId"].GetString(), groupVal["packageId"].GetStringLength());
                if (!ParsePackageIdHex(idHex, group.expectedPackageId)) {
                    LOG_E(TAG, "invalid group packageId in %s", PKG_META_FILENAME);
                    return false;
                }

                const auto     volumesValue  = groupVal["volumes"].GetArray();
                const uint32_t expectedCount = groupVal["volumeCount"].GetUint();
                if (expectedCount == 0 || expectedCount > PKG_MAX_VOLUMES || volumesValue.Size() != expectedCount) {
                    LOG_E(TAG, "volumeCount mismatch for group '%s' in %s", group.name.c_str(), PKG_META_FILENAME);
                    return false;
                }

                group.volumes.reserve(volumesValue.Size());
                for (const auto &value : volumesValue) {
                    if (!value.IsObject() || !value.HasMember("file") || !value["file"].IsString() ||
                        !value.HasMember("size") || !value["size"].IsUint64()) {
                        LOG_E(TAG, "invalid volume entry in %s", PKG_META_FILENAME);
                        return false;
                    }
                    const std::string_view fileName(value["file"].GetString(), value["file"].GetStringLength());
                    const uint64_t         expectedSize = value["size"].GetUint64();
                    if (!IsPlainPackageFileName(fileName) || expectedSize == 0 ||
                        !seenVolumeFiles.insert(FoldPackagePathAsciiLower(fileName)).second) {
                        LOG_E(TAG, "invalid or duplicate volume filename/size in %s", PKG_META_FILENAME);
                        return false;
                    }
                    group.volumes.push_back({std::string(fileName), expectedSize});
                }

                groups.push_back(std::move(group));
            }
            return true;
        }

    } // namespace

    FileSystemPtr CreateBundleFileSystem(const FileSystemPtr &base)
    {
        if (base == nullptr) {
            return nullptr;
        }

        if (!base->FileExist(FilePath(PKG_META_FILENAME))) {
            if (base->FileExist(FilePath("resource.meta")) || base->FileExist(FilePath("shader.meta"))) {
                LOG_E(TAG, "legacy v1 package manifest (resource.meta/shader.meta) is unsupported; repack with SKYPGK2 package.meta");
                return nullptr;
            }
            return base;
        }

        std::vector<PackageGroupSpec> groups;
        if (!ParsePackageManifest(base, groups)) {
            return nullptr;
        }
        return PackageFileSystem::Create(base, groups);
    }

} // namespace sky
