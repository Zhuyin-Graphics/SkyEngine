//
// Mesh asset writer: maps cooked data onto the MeshAssetData / SkeletonAssetData
// payloads (mirrors aurora/cook/image/ImageAssetWriter.h).
//

#pragma once

#include <animation/assets/SkeletonAsset.h>
#include <aurora/cook/mesh/MeshProcess.h>
#include <span>
#include <vector>

namespace sky::aurora::cook {

    struct MeshBuildConfig;

    MeshCookStatus AssembleAndOptimizeMesh(const CookMeshSource  &source,
                                           const MeshBuildConfig &config,
                                           CookedMesh            &out,
                                           bool                   allowOptimize = true);
    MeshCookStatus BindMeshMaterials(Asset<Mesh> &asset, std::span<const Uuid> materials);
    void           CommitMeshBulk(Asset<Mesh> &asset);
    MeshCookStatus PopulateMeshBuildProduct(Asset<Mesh>           &asset,
                                            const CookedMesh      &mesh,
                                            std::span<const Uuid>  materials,
                                            std::vector<Uuid>     *outDependencies = nullptr);
    void           WriteMeshAsset(const CookedMesh &mesh, MeshAssetData &out);
    void           WriteMeshAssetHeader(const CookedMesh &mesh, MeshAssetData &out);
    void           WriteSkeletonAsset(const CookMeshSource &source, animation::SkeletonAssetData &out);

} // namespace sky::aurora::cook
