//
// Created by blues on 2024/6/16.
//

#pragma once

#include <atomic>
#include <core/event/Event.h>
#include <core/file/FileSystem.h>
#include <core/template/ReferenceObject.h>
#include <core/util/Uuid.h>
#include <framework/serialization/Any.h>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace sky {

    class AssetPublicationGuard;
    struct SourceSnapshot;

    // Ordered source mount in the logical namespace (earlier mounts shadow later ones).
    struct AssetMount {
        std::string id;          // stable id, e.g. "workspace", "engine"
        std::string displayName; // human-readable label, e.g. "Project", "Engine"
        bool        writable = false;
    };

    // Source asset registration entry.
    struct AssetSourceInfo : public RefObject {
        FilePath                               path;     // logical source path within the mounted namespace
        std::string                            name;     // optional alias used to load by name
        std::string                            ext;      // file extension (drives AssetBuilder selection)
        std::string                            mount;    // owning mount id (see AssetMount::id)
        std::shared_ptr<std::atomic<uint64_t>> revision = std::make_shared<std::atomic<uint64_t>>(1);
        Uuid                                   uuid;     // stable asset UUID
        std::vector<Uuid>                      dependencies;

        CounterPtr<AssetSourceInfo> Clone(bool copyDependencies = true) const
        {
            CounterPtr<AssetSourceInfo> copy = new AssetSourceInfo;
            copy->path                       = path;
            copy->name                       = name;
            copy->ext                        = ext;
            copy->mount                      = mount;
            copy->revision                   = revision;
            copy->uuid                       = uuid;
            if (copyDependencies) {
                copy->dependencies = dependencies;
            }
            return copy;
        }
    };
    using AssetSourcePtr = CounterPtr<AssetSourceInfo>;

    enum class AssetBuildRetCode : uint32_t {
        SUCCESS = 0,
        FAILED,
        SKIPPED,
        END,
    };

    using ProductBundleKey = std::string;

    struct AssetBuildRequest {
        FilePtr                                      file;
        AssetSourcePtr                               assetInfo;
        std::shared_ptr<const AssetPublicationGuard> publication;
        std::shared_ptr<const SourceSnapshot>        snapshot;
        std::string                                  inputFingerprint;
        std::string                                  localRevision;
        uint64_t                                     sourceRevision = 0;
        std::string                                  cookJson;
        ProductBundleKey                             target; // concrete cook target and materialized output key
        // Resolved sparse override map (for diagnostics / builders without a reflected settings struct).
        std::map<std::string, std::string> settings;
        // Strongly typed reflected settings resolved from cook_targets.jsonc + per-asset override.
        Any resolvedSettings;
    };

    struct AssetBuildResult {
        Uuid              uuid;
        ProductBundleKey  target;
        AssetBuildRetCode retCode = AssetBuildRetCode::FAILED;
        std::string       error;
        Uuid              requestId;
        uint64_t          cookSessionId = 0;
    };
} // namespace sky
