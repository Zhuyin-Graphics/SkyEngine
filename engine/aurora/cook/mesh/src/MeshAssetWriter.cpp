//
// Mesh asset writer (see MeshAssetWriter.h).
//

#include <aurora/cook/mesh/MeshAssetWriter.h>

#include <aurora/cook/mesh/MeshAssembler.h>
#include <aurora/cook/mesh/MeshBuildConfig.h>
#include <aurora/cook/mesh/MeshOptimizer.h>

#include <algorithm>

namespace sky::aurora::cook {

    MeshCookStatus AssembleAndOptimizeMesh(const CookMeshSource  &source,
                                           const MeshBuildConfig &config,
                                           CookedMesh            &out,
                                           bool                   allowOptimize)
    {
        if (const auto status = MeshAssembler({&source, &config, &out}).DoWork(); !status) {
            return status;
        }
        if (allowOptimize && (config.optimize || config.lodLevels > 1)) {
            if (const auto status = MeshOptimizer({&out, &config}).DoWork(); !status) {
                return status;
            }
        }
        return {};
    }

    MeshCookStatus BindMeshMaterials(Asset<Mesh> &asset, std::span<const Uuid> materials)
    {
        std::vector<Uuid> slots(materials.begin(), materials.end());
        uint32_t          count = 0;
        for (const auto &part : asset.Data().subMeshes) {
            if (part.materialIndex >= 8192)
                return {MeshCookError::InvalidData, "Mesh material slot exceeds the product limit"};
            count = std::max(count, part.materialIndex + 1);
        }
        if (slots.size() > 8192 || slots.size() < count || std::any_of(slots.begin(), slots.end(), [](const Uuid &id) { return !id; }))
            return {MeshCookError::InvalidData, "Mesh material slots are incomplete or exceed the product limit"};
        std::vector<Uuid> dependencies;
        for (const auto &id : slots)
            if (std::find(dependencies.begin(), dependencies.end(), id) == dependencies.end())
                dependencies.push_back(id);
        asset.Data().materials = std::move(slots);
        for (const auto &id : dependencies)
            asset.AddDependencies(id);
        return {};
    }

    void CommitMeshBulk(Asset<Mesh> &asset)
    {
        // Order must match vertexOffset / indexOffset / extraLods written by WriteMeshAssetHeader.
        auto &data = asset.Data();
        if (!data.vertexData.empty()) {
            asset.AddBulk(data.vertexData.data(), data.vertexData.size());
        }
        if (!data.indexData.empty()) {
            asset.AddBulk(data.indexData.data(), data.indexData.size());
        }
        for (const auto &lodBytes : data.extraLodIndexData) {
            if (!lodBytes.empty()) {
                asset.AddBulk(lodBytes.data(), lodBytes.size());
            }
        }
        data.vertexData.clear();
        data.indexData.clear();
        data.extraLodIndexData.clear();
    }

    MeshCookStatus PopulateMeshBuildProduct(Asset<Mesh>           &asset,
                                            const CookedMesh      &mesh,
                                            std::span<const Uuid>  materials,
                                            std::vector<Uuid>     *outDependencies)
    {
        asset.ResetDependencies();
        WriteMeshAsset(mesh, asset.Data());
        if (const auto status = BindMeshMaterials(asset, materials); !status) {
            return status;
        }
        if (outDependencies != nullptr) {
            for (const auto &material : asset.Data().materials) {
                if (material && std::find(outDependencies->begin(), outDependencies->end(), material) == outDependencies->end()) {
                    outDependencies->push_back(material);
                }
            }
        }
        CommitMeshBulk(asset);
        return {};
    }

    void WriteMeshAsset(const CookedMesh &mesh, MeshAssetData &out)
    {
        WriteMeshAssetHeader(mesh, out);
        out.vertexData = mesh.vertexData;
        out.indexData  = mesh.indexData;
        out.extraLodIndexData.clear();
        out.extraLodIndexData.reserve(mesh.extraLods.size());
        for (const auto &lod : mesh.extraLods) {
            out.extraLodIndexData.push_back(lod.indexData);
        }
    }

    void WriteMeshAssetHeader(const CookedMesh &mesh, MeshAssetData &out)
    {
        out.clear();
        out.version = MeshAssetData::CURRENT_VERSION;

        out.vertexStride = mesh.vertexStride;
        out.vertexCount  = mesh.vertexCount;
        out.indexCount   = mesh.indexCount;
        out.indexType    = mesh.indexType;
        out.attributes   = mesh.attributes;

        out.subMeshes = mesh.subMeshes;
        out.bounds    = BoundingBoxSphere(mesh.bounds);

        out.skinInput    = mesh.skinInput;
        out.slotBounds   = mesh.slotBounds;
        out.vertexOffset = 0;
        out.vertexSize   = mesh.vertexData.size();
        out.indexOffset  = out.vertexSize;
        out.indexSize    = mesh.indexData.size();
        uint64_t cursor  = out.indexOffset + out.indexSize;
        out.extraLods.reserve(mesh.extraLods.size());
        for (const auto &lod : mesh.extraLods) {
            MeshLodData dst{};
            dst.distance    = lod.distance;
            dst.indexOffset = cursor;
            dst.indexSize   = lod.indexData.size();
            dst.indexCount  = lod.indexCount;
            dst.subMeshes   = lod.subMeshes;
            cursor += dst.indexSize;
            out.extraLods.push_back(std::move(dst));
        }
    }

    void WriteSkeletonAsset(const CookMeshSource &source, animation::SkeletonAssetData &out)
    {
        out.clear();
        out.version = animation::SkeletonAssetData::CURRENT_VERSION;
        out.boneData.resize(source.bones.size());
        out.refPos.resize(source.bones.size());
        for (size_t i = 0; i < source.bones.size(); ++i) {
            out.boneData[i].name        = Name(source.bones[i].name.c_str());
            out.boneData[i].parentIndex = source.bones[i].parentIndex;
            out.refPos[i]               = source.bones[i].refTransform;
        }
    }

} // namespace sky::aurora::cook
