//
// Created on 2026/12/02.
//

#pragma once

#include <core/util/Uuid.h>
#include <framework/asset/AssetProduct.h>

#include <atomic>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace sky::pcg::city {
    struct CityBuildRequest {
        std::filesystem::path   project, document, stage;
        std::string             target;
        bool                    publish = false, planOnly = false;
        const std::atomic_bool *cancelled = nullptr;
    };
    struct CityBuildReport {
        uint64_t    cells = 0, actors = 0, triangles = 0, sourceGlbBytes = 0;
        uint64_t    hlodClusters = 0, hlod2Clusters = 0, instancedBatches = 0;
        double      planMilliseconds = 0, geometryMilliseconds = 0, sourceMilliseconds = 0;
        std::string planningDigest, geometryDigest;
    };
    struct ModuleStatisticsRecordRef {
        Uuid             sourceUuid;
        std::string_view target;
    };
    bool SelectModuleStatisticsIndex(std::span<const ModuleStatisticsRecordRef> records,
                                     const Uuid                              &moduleUuid,
                                     std::string_view                         requestedTarget,
                                     size_t                                  &outIndex,
                                     std::string                             &outError);
    // Stage must be a new directory outside the active asset tree. Publication reuses Framework's source transaction.
    ProductStatus BuildCity(const CityBuildRequest &request, CityBuildReport &report);
} // namespace sky::pcg::city
