#include "PhysicsAssetCodec.h"
#include <builder/physics/PhysicsAssetBuilder.h>

#include <framework/asset/AssetDataBase.h>
#include <framework/asset/AssetManager.h>
#include <jolt/PhysicsAssets.h>
#include <jolt/PhysicsBodyData.h>
#include <navigation/NaviGeometryProvider.h>
#include <physics/PhysicsShapeMesh.h>

#include <cstring>
#include <vector>

namespace sky::phy {
    namespace {
        void EmitCollisionMeshToNavSink(const CollisionMeshInstance &instance, ai::INaviGeometrySink &sink)
        {
            if (!instance.mesh || instance.mesh->views.empty() || instance.mesh->vtxStride < sizeof(Vector3) ||
                instance.mesh->position.size() % instance.mesh->vtxStride != 0) {
                return;
            }
            const size_t vtxCount = instance.mesh->position.size() / instance.mesh->vtxStride;
            if (vtxCount == 0) {
                return;
            }
            std::vector<Vector3> vertices(vtxCount);
            for (size_t i = 0; i < vtxCount; ++i) {
                Vector3 v;
                std::memcpy(&v, instance.mesh->position.data() + i * instance.mesh->vtxStride, sizeof(v));
                vertices[i] = instance.transform.Translate(v);
            }

            std::vector<uint32_t> indices;
            if (instance.mesh->indexType == IndexType::U32) {
                const size_t idxCount = instance.mesh->indexRaw.size() / sizeof(uint32_t);
                indices.resize(idxCount);
                if (idxCount > 0) {
                    std::memcpy(indices.data(), instance.mesh->indexRaw.data(), idxCount * sizeof(uint32_t));
                }
            } else {
                const size_t idxCount = instance.mesh->indexRaw.size() / sizeof(uint16_t);
                indices.resize(idxCount);
                for (size_t i = 0; i < idxCount; ++i) {
                    uint16_t idx = 0;
                    std::memcpy(&idx, instance.mesh->indexRaw.data() + i * sizeof(uint16_t), sizeof(idx));
                    indices[i] = idx;
                }
            }

            const float detSign = instance.transform.scale.x * instance.transform.scale.y * instance.transform.scale.z;
            if (detSign < 0.f) {
                for (size_t i = 0; i + 2 < indices.size(); i += 3) {
                    std::swap(indices[i + 1], indices[i + 2]);
                }
            }
            if (indices.size() >= 3 && indices.size() % 3 == 0) {
                sink.AddTriangles(vertices.data(), static_cast<uint32_t>(vertices.size()), indices.data(), static_cast<uint32_t>(indices.size()));
            }
        }
    } // namespace

    bool RegisterPhysicsCookGeometry()
    {
        return ai::NaviCookGeometryRegistry::Get().Register(
            MakeComponentTypeId(kPhysicsBodyComponentName),
            [](const Any              &persistentData,
               const Transform        &worldTransform,
               const AABB             &,
               const ProductBundleKey &bundle,
               ai::INaviGeometrySink  &sink,
               std::string            &error) {
                const auto *body = persistentData.GetAsConst<PhysicsBodyData>();
                if (body == nullptr || body->kind != BodyKind::Static || body->isTrigger) {
                    return true;
                }
                const ShapeDesc *resolvedShape = &body->shape;
                CollisionSource  decodedCollision;
                if (body->shapeSource == PhysicsShapeSource::Asset) {
                    if (!body->collisionAsset) {
                        error = "Static PhysicsBodyComponent references an empty Collision asset";
                        return false;
                    }
                    auto                  *manager = AssetManager::Get();
                    AssetProductInspection inspection;
                    ProductStatus          status = manager->InspectProduct(body->collisionAsset.GetId(), bundle, inspection);
                    if (!status && !bundle.empty()) {
                        status = manager->InspectProduct(body->collisionAsset.GetId(), {}, inspection);
                    }
                    if (!status || inspection.type != COLLISION_ASSET_TYPE || !inspection.payload) {
                        error = "Failed to inspect cooked PhysicsCollision product for navmesh baking: " + status.Describe();
                        return false;
                    }
                    std::string text;
                    if (!ReadPhysicsText(inspection.payload->GetStream(), text)) {
                        error = "Failed to read cooked PhysicsCollision payload for navmesh baking";
                        return false;
                    }
                    if (const auto parsed = ParseCollision(text, decodedCollision); !parsed) {
                        error = "Failed to parse cooked PhysicsCollision payload for navmesh baking: " + parsed.message;
                        return false;
                    }
                    resolvedShape = &decodedCollision.shape;
                }
                std::vector<CollisionMeshInstance> instances;
                CollectShapeCollisionMeshes(*resolvedShape, worldTransform, instances);
                for (const auto &instance : instances) {
                    EmitCollisionMeshToNavSink(instance, sink);
                }
                return true;
            },
            [](const Any &persistentData, std::vector<Uuid> &outUpstreamProducts) {
                const auto *body = persistentData.GetAsConst<PhysicsBodyData>();
                if (body != nullptr && body->kind == BodyKind::Static && !body->isTrigger &&
                    body->shapeSource == PhysicsShapeSource::Asset && body->collisionAsset) {
                    outUpstreamProducts.push_back(body->collisionAsset.GetId());
                }
            });
    }

    void UnregisterPhysicsCookGeometry()
    {
        ai::NaviCookGeometryRegistry::Get().Unregister(MakeComponentTypeId(kPhysicsBodyComponentName));
    }

    const std::vector<std::string> &PhysicsAssetBuilder::GetExtensions() const
    {
        static const std::vector<std::string> extensions{".collision", ".physmat"};
        return extensions;
    }

    std::string_view PhysicsAssetBuilder::QueryType(const std::string &extension) const
    {
        return extension == ".collision" ? COLLISION_ASSET_TYPE : extension == ".physmat" ? MATERIAL_ASSET_TYPE : std::string_view{};
    }

    void PhysicsAssetBuilder::Request(const AssetBuildRequest &request, AssetBuildResult &result)
    {
        result.retCode = AssetBuildRetCode::FAILED;
        result.error   = "Invalid physics asset build request";
        if (!request.assetInfo || !request.assetInfo->uuid || !request.file)
            return;
        result.uuid        = request.assetInfo->uuid;
        result.target      = request.target;
        const auto  type   = QueryType(request.assetInfo->ext);
        auto        stream = request.file->ReadAsArchive();
        std::string source, encoded;
        if (type.empty() || !stream || !ReadPhysicsText(stream->GetStream(), source))
            return;
        PhysicsStatus status;
        if (type == COLLISION_ASSET_TYPE) {
            CollisionSource geometry;
            status = ParseCollision(source, geometry);
            if (status)
                status = WriteCollision(geometry, encoded);
        } else {
            PhysicsMaterialData material;
            status = ParsePhysicsMaterial(source, material);
            if (status)
                status = WritePhysicsMaterial(material, encoded);
        }
        if (!status) {
            result.error = status.message;
            return;
        }
        const AssetProductData product{request.assetInfo->uuid, std::string(type), {}, {encoded.begin(), encoded.end()}};
        const auto            &bundle    = request.target;
        const auto             published = AssetManager::Get()->SaveProductData(std::span(&product, 1), bundle, request.publication);
        if (!published) {
            result.error = published.Describe();
            return;
        }
        request.assetInfo->dependencies.clear();
        result.error.clear();
        result.retCode = AssetBuildRetCode::SUCCESS;
    }
} // namespace sky::phy
