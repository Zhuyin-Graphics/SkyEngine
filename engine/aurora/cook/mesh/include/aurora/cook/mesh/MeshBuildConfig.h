//
// Unified mesh cook configuration driven by `configs/cook_targets.jsonc` and per-asset overrides.
//

#pragma once

#include <core/util/Uuid.h>
#include <framework/asset/AssetCommon.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sky {
    class CookConfig;
}

namespace sky::aurora {
    struct MeshSubMeshData;
}

namespace sky::aurora::cook {

    struct MeshCookStatus;
    struct CookMeshSource;
    struct ProceduralMeshResult;

    struct MeshBuildConfig {
        Uuid        defaultMaterial;
        bool        tangents                 = true;  // keep tangent attribute when the source has one
        bool        optimize                 = true;  // meshopt vertex cache / overdraw / vertex fetch
        bool        skinning                 = true;  // emit independent Skin and Skeleton products for skinned sources
        bool        mergeSubMeshesByMaterial = true;  // group indices by materialIndex to avoid per-primitive draw calls
        uint32_t    lodLevels                = 1;     // total LODs (1..8); >1 auto-simplifies via meshopt_simplify
        float       lodTargetRatio           = 0.5f;  // target triangle ratio per successive LOD level
        float       lodTargetError           = 0.02f; // meshopt_simplify base target error
        float       lodDistanceScale         = 4.0f;  // switch distance = bounds.radius * lodDistanceScale * 2^(level-1)
        std::string materialBindings;                 // optional per-asset JSON map of imported material name -> UUID
    };

    using MeshCookSettings = MeshBuildConfig;

    // Owned by Aurora.Cook metadata phase; consumers only bind instances.
    void RegisterMeshCookSettings();

    bool ValidateMeshCookSettings(const MeshBuildConfig &config, std::string &error);

    bool ResolveMeshCookSettingsFromRequest(const AssetBuildRequest &request, MeshBuildConfig &out, std::string &error);

    bool ResolveMeshCookSettingsFromCookConfig(const CookConfig &config, const std::string &target, MeshBuildConfig &out, std::string &error);

    MeshCookStatus PopulateProceduralMeshSource(ProceduralMeshResult &evaluated,
                                                std::string_view      sourceKey,
                                                CookMeshSource       &outSource,
                                                std::vector<Uuid>    &outExplicitMaterials);

    MeshCookStatus ComputeMaterialSlotCount(size_t                           declaredSlotCount,
                                            std::span<const MeshSubMeshData> subMeshes,
                                            uint32_t                        &outSlotCount);

    MeshCookStatus ResolveMeshMaterials(const MeshBuildConfig &config, uint32_t slotCount, std::span<const Uuid> supplied, std::vector<Uuid> &out);

    MeshCookStatus ResolveSparseMeshMaterials(const MeshBuildConfig &config,
                                              uint32_t               slotCount,
                                              std::span<const Uuid>  explicitSlots,
                                              std::vector<Uuid>     &out);

    MeshCookStatus ResolveMeshSourceMaterials(const MeshBuildConfig          &config,
                                              std::span<const CookMeshSource> sources,
                                              std::string_view                bindings,
                                              std::vector<std::vector<Uuid>> &out);

} // namespace sky::aurora::cook
