//
// Created on 2026/10/16.
//

#include "prepare/PreparedScene.h"

#include "resource/RenderResourceManager.h"

#include <algorithm>
#include <array>
#include <aurora/resource/LodGroup.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>
#include <unordered_map>

namespace sky::aurora {
    namespace {
        struct BindingKey {
            uint32_t            sceneIndex       = 0;
            uint32_t            sceneGeneration  = 0;
            uint32_t            entityIndex      = 0;
            uint32_t            entityGeneration = 0;
            ResourceBindingSlot slot             = ResourceBindingSlot::MESH;
            bool                operator==(const BindingKey &) const = default;
        };
        struct BindingKeyHash {
            size_t operator()(const BindingKey &k) const noexcept
            {
                uint64_t h = (uint64_t(k.sceneIndex) << 32) | k.sceneGeneration;
                h ^= ((uint64_t(k.entityIndex) << 32) | k.entityGeneration) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                h ^= static_cast<uint64_t>(k.slot) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                return static_cast<size_t>(h);
            }
        };
        BindingKey Key(RenderEntityRef entity, ResourceBindingSlot slot)
        {
            return {entity.scene.index, entity.scene.generation, entity.entity.index, entity.entity.generation, slot};
        }
        using Bindings = std::unordered_map<BindingKey, ResolvedResourceBinding, BindingKeyHash>;

        bool Finite(const AABB &b)
        {
            return std::isfinite(b.min.x) && std::isfinite(b.min.y) && std::isfinite(b.min.z) && std::isfinite(b.max.x) && std::isfinite(b.max.y) &&
                   std::isfinite(b.max.z);
        }
        bool Compatible(const RenderResourceKey &selected, const RenderResourceKey &desired)
        {
            return selected.product == desired.product && selected.usageVariant == desired.usageVariant &&
                   selected.deviceEpoch == desired.deviceEpoch && selected.revision <= desired.revision;
        }
        std::shared_ptr<const ResourceVersionData> Select(const FrozenPrepareContext  &context,
                                                          const Bindings              &bindings,
                                                          RenderEntityRef              entity,
                                                          ResourceBindingSlot          slot,
                                                          const RenderResourceBinding &desired)
        {
            const auto it = bindings.find(Key(entity, slot));
            if (it == bindings.end())
                return {};
            const auto &binding = it->second;
            if (binding.desired != desired.resource || binding.subscriber.bindingRevision != desired.bindingRevision) {
                context.Fail("Resource snapshot does not match the frozen entity binding");
                return {};
            }
            return binding.selected;
        }

        void PrepareMeshes(const FrozenPrepareContext  &context,
                           SceneId                      scene,
                           const Bindings              &bindings,
                           const RenderResourceManager *resourceManager)
        {
            context.Write<PreparedMesh, RenderTransform, RenderVisibility, SceneMeshComponent, Optional<RenderSkinning>, Optional<RenderInstances>>(scene)
                .ForEachInvalidated(
                    [&](RenderEntityId id, const PreparedMesh &object) {
                        const auto &v = object.value;
                        if (v.selectedMesh != Select(context, bindings, {scene, id}, ResourceBindingSlot::MESH, v.mesh) ||
                            v.selectedMaterial != Select(context, bindings, {scene, id}, ResourceBindingSlot::MATERIAL, v.material)) {
                            return true;
                        }
                        if (resourceManager != nullptr) {
                            if (!v.meshHandle.IsValid() || !v.materialHandle.IsValid()) {
                                return true;
                            }
                            for (const auto &entry : v.lodChain) {
                                if (!entry.meshHandle.IsValid() || !entry.materialHandle.IsValid()) {
                                    return true;
                                }
                            }
                        }
                        return false;
                    },
                    [&](RenderEntityId id, PreparedMesh::Value &object, const RenderTransform &transform, const RenderVisibility &visibility,
                        const SceneMeshComponent &mesh, const RenderSkinning *skinning, const RenderInstances *instances) {
                        object.world            = transform.world;
                        object.mesh             = mesh.mesh;
                        object.material         = mesh.material;
                        object.meshHandle       = mesh.meshHandle;
                        object.materialHandle   = mesh.materialHandle;
                        object.lodChain         = mesh.lodChain;
                        object.visibilityMask   = visibility.mask;
                        object.tags             = visibility.tags;
                        object.subMesh          = mesh.subMesh;
                        object.castShadow       = mesh.castShadow;
                        object.receiveShadow    = mesh.receiveShadow;
                        object.temporalReset    = visibility.temporalReset;
                        object.minDrawDistance  = visibility.minDrawDistance;
                        object.maxDrawDistance  = visibility.maxDrawDistance;
                        object.skinning         = skinning ? skinning->data : nullptr;
                        object.instances        = instances ? instances->data : nullptr;
                        object.selectedMesh     = Select(context, bindings, {scene, id}, ResourceBindingSlot::MESH, mesh.mesh);
                        object.selectedMaterial = Select(context, bindings, {scene, id}, ResourceBindingSlot::MATERIAL, mesh.material);

                        if (resourceManager != nullptr) {
                            if (!object.meshHandle.IsValid() && object.selectedMesh) {
                                object.meshHandle = resourceManager->FindMeshHandleByKey(object.selectedMesh->resource);
                            } else if (!object.meshHandle.IsValid() && object.mesh.resource.product) {
                                object.meshHandle = resourceManager->FindMeshHandleByKey(object.mesh.resource);
                            }
                            if (!object.materialHandle.IsValid() && object.selectedMaterial) {
                                object.materialHandle = resourceManager->FindMaterialInstanceHandleByKey(object.selectedMaterial->resource);
                            } else if (!object.materialHandle.IsValid() && object.material.resource.product) {
                                object.materialHandle = resourceManager->FindMaterialInstanceHandleByKey(object.material.resource);
                            }
                            for (auto &entry : object.lodChain) {
                                if (!entry.meshHandle.IsValid() && entry.mesh.resource.product) {
                                    entry.meshHandle = resourceManager->FindMeshHandleByKey(entry.mesh.resource);
                                }
                                if (!entry.materialHandle.IsValid() && entry.material.resource.product) {
                                    entry.materialHandle = resourceManager->FindMaterialInstanceHandleByKey(entry.material.resource);
                                }
                            }
                        }

                        std::optional<AABB> localMeshBounds;
                        if (object.selectedMesh && object.selectedMesh->metadata.bounds) {
                            localMeshBounds = object.selectedMesh->metadata.bounds;
                        } else if (resourceManager != nullptr) {
                            const MeshResHandle boundsHandle =
                                object.meshHandle.IsValid()
                                    ? object.meshHandle
                                    : (!object.lodChain.empty() ? object.lodChain.front().meshHandle : MeshResHandle{});
                            if (boundsHandle.IsValid()) {
                                if (const auto *meshSlot = resourceManager->FindMeshReadOnly(boundsHandle)) {
                                    if (meshSlot->vertexBuffer.IsValid() && Finite(meshSlot->bounds)) {
                                        localMeshBounds = meshSlot->bounds;
                                    }
                                }
                            }
                        }

                        object.worldBounds.reset();
                        if (object.skinning && object.instances) {
                            context.Fail("Render entity cannot combine skinning and instancing");
                            return;
                        }
                        if (object.skinning) {
                            if (mesh.mesh.resource.product && mesh.mesh.resource.product != object.skinning->binding.mesh) {
                                context.Fail("Skinning binding does not match entity mesh product");
                                return;
                            }
                            // Skinning never falls back independently of the exact mesh used for its palette and bounds.
                            if (object.selectedMesh && object.selectedMesh->resource != mesh.mesh.resource) {
                                object.selectedMesh.reset();
                            }
                            if (object.selectedMaterial && object.selectedMaterial->resource != mesh.material.resource) {
                                object.selectedMaterial.reset();
                            }
                            object.worldBounds = AABB::Transform(object.skinning->bounds, transform.world);
                            if (!Finite(*object.worldBounds)) {
                                context.Fail("Transformed skinned bounds overflowed");
                            }
                        } else if (object.instances) {
                            if (object.instances->localBounds) {
                                object.worldBounds = AABB::Transform(*object.instances->localBounds, transform.world);
                            } else if (localMeshBounds) {
                                AABB combined{Vector3{std::numeric_limits<float>::max()}, Vector3{-std::numeric_limits<float>::max()}};
                                for (const auto &instMatrix : object.instances->transforms) {
                                    const auto b = AABB::Transform(*localMeshBounds, transform.world * instMatrix);
                                    combined.Merge(b);
                                }
                                object.worldBounds = combined;
                            }
                            if (object.worldBounds && !Finite(*object.worldBounds)) {
                                context.Fail("Transformed instanced bounds overflowed");
                            }
                        } else if (localMeshBounds) {
                            object.worldBounds = AABB::Transform(*localMeshBounds, transform.world);
                            if (!Finite(*object.worldBounds)) {
                                context.Fail("Transformed object bounds overflowed");
                            }
                        }
                    });
        }

        void PrepareLights(const FrozenPrepareContext &context, SceneId scene)
        {
            context.Write<PreparedLight, RenderTransform, RenderVisibility, RenderLight>(scene).ForEachDirty(
                [&](RenderEntityId, PreparedLight::Value &object, const RenderTransform &transform, const RenderVisibility &visibility,
                    const RenderLight &light) {
                    object.position       = {transform.world.v[12], transform.world.v[13], transform.world.v[14]};
                    object.light          = light.value;
                    object.visibilityMask = visibility.mask;
                    object.lightBounds.reset();
                    if (light.value.kind != RenderLightKind::DIRECTIONAL && light.value.intensity > 0 && light.value.range > 0) {
                        object.lightBounds = AABB{object.position - Vector3(light.value.range), object.position + Vector3(light.value.range)};
                        if (!Finite(*object.lightBounds))
                            context.Fail("Point light bounds overflowed");
                    }
                });
        }

        // Homogeneous zero-to-one clip depth also supports reverse-Z; touching bounds remain visible.
        bool Visible(const AABB &bounds, const Matrix4 &clip)
        {
            std::array<bool, 6> outside{true, true, true, true, true, true};
            for (uint32_t corner = 0; corner != 8; ++corner) {
                const auto p = clip * Vector4{corner & 1 ? bounds.max.x : bounds.min.x, corner & 2 ? bounds.max.y : bounds.min.y,
                                              corner & 4 ? bounds.max.z : bounds.min.z, 1};
                const float e        = 1e-5f * std::max({1.0f, std::abs(p.x), std::abs(p.y), std::abs(p.z), std::abs(p.w)});
                const float planes[] = {p.x + p.w, p.w - p.x, p.y + p.w, p.w - p.y, p.z, p.w - p.z};
                for (size_t i = 0; i != outside.size(); ++i)
                    outside[i] = outside[i] && planes[i] < -e;
            }
            return std::none_of(outside.begin(), outside.end(), [](bool b) { return b; });
        }

        void ExtractViewMeshes(const FrozenPrepareContext                                     &context,
                               const ViewDesc                                                 &view,
                               bool                                                            sceneGeometry,
                               const Matrix4                                                  &rasterClip,
                               const std::unordered_map<const RenderSkinningData *, uint32_t> &skinning,
                               const std::unordered_map<const RenderInstanceData *, uint32_t> &instances,
                               const RenderResourceManager                                    *resourceManager,
                               PreparedViewChunkBuckets                                       &viewBuckets)
        {
            const size_t chunkIndex = context.Chunk() ? context.Chunk()->index : 0u;
            if (chunkIndex >= viewBuckets.meshChunks.size()) {
                context.Fail("View mesh chunk index out of range");
                return;
            }
            auto &bucket = viewBuckets.meshChunks[chunkIndex];
            bucket.arenaDraws       = {};
            bucket.arenaDrawCount   = 0;
            bucket.arenaShadows     = {};
            bucket.arenaShadowCount = 0;
            bucket.fallbackDraws.clear();
            bucket.fallbackShadows.clear();
            bucket.objects.clear();
            bucket.draws.clear();
            bucket.shadowCasters.clear();
            bucket.sceneGeometry.clear();

            const size_t chunkRows = context.Chunk() ? context.Chunk()->count : 0u;
            if (FrameGraphArena *arena = CurrentPrepareWorkerArena(); arena != nullptr && chunkRows > 0u) {
                bucket.arenaDraws   = arena->AllocateArray<PreparedDrawItem>(chunkRows);
                bucket.arenaShadows = arena->AllocateArray<PreparedDrawItem>(chunkRows);
            }

            const auto pushDrawItem = [&](PreparedDrawItem item) {
                if (bucket.arenaDrawCount < bucket.arenaDraws.size()) {
                    bucket.arenaDraws[bucket.arenaDrawCount++] = item;
                } else {
                    bucket.fallbackDraws.push_back(item);
                }
            };
            const auto pushShadowItem = [&](PreparedDrawItem item) {
                if (bucket.arenaShadowCount < bucket.arenaShadows.size()) {
                    bucket.arenaShadows[bucket.arenaShadowCount++] = item;
                } else {
                    bucket.fallbackShadows.push_back(item);
                }
            };

            context.Read<PreparedMesh>(view.scene).ForEach([&](RenderEntityId id, const PreparedMesh &data) {
                if (!data.valid) {
                    context.Fail("View extraction requires published mesh data");
                    return;
                }
                const auto &object = data.value;
                if (!(object.visibilityMask & view.visibilityMask))
                    return;
                if (!(object.tags & view.drawTags))
                    return;

                Vector3 center{object.world.v[12], object.world.v[13], object.world.v[14]};
                if (object.worldBounds)
                    center = object.worldBounds->min * 0.5f + object.worldBounds->max * 0.5f;
                const double x        = double(center.x) - view.cameraPosition.x;
                const double y        = double(center.y) - view.cameraPosition.y;
                const double z        = double(center.z) - view.cameraPosition.z;
                const double distance = std::sqrt(x * x + y * y + z * z);
                if (object.minDrawDistance > 0.f && distance < double(object.minDrawDistance))
                    return;
                if (object.maxDrawDistance > 0.f && distance >= double(object.maxDrawDistance))
                    return;

                const BoundingBoxSphere worldSphere = object.worldBounds ? BoundingBoxSphere(*object.worldBounds)
                                                                         : BoundingBoxSphere(center, Vector3{0.f, 0.f, 0.f}, 1.f);
                const float             screenSize  = LodGroup::CalculateScreenSize(worldSphere, view.cameraPosition, view.projection);

                RenderResourceBinding     activeMeshBinding     = object.mesh;
                RenderResourceBinding     activeMaterialBinding = object.material;
                MeshResHandle             activeMeshHandle      = object.meshHandle;
                MaterialInstanceResHandle activeMaterialHandle  = object.materialHandle;
                uint32_t                  activeSubMesh         = object.subMesh;
                uint32_t                  lod                   = 0u;

                const MeshResourceSlot     *meshSlot = resourceManager ? resourceManager->FindMeshReadOnly(activeMeshHandle) : nullptr;
                const MaterialInstanceSlot *matSlot  = resourceManager ? resourceManager->FindMaterialInstanceReadOnly(activeMaterialHandle) : nullptr;

                if (!object.lodChain.empty()) {
                    size_t selectedIdx = 0u;
                    for (int32_t i = static_cast<int32_t>(object.lodChain.size()) - 1; i >= 0; --i) {
                        if (object.lodChain[static_cast<size_t>(i)].screenSizeThreshold >= screenSize) {
                            selectedIdx = static_cast<size_t>(i);
                            break;
                        }
                    }
                    const auto &chosen    = object.lodChain[selectedIdx];
                    activeMeshBinding     = chosen.mesh;
                    activeMaterialBinding = chosen.material;
                    activeMeshHandle      = chosen.meshHandle;
                    activeMaterialHandle  = chosen.materialHandle;
                    activeSubMesh         = chosen.subMesh;
                    lod                   = chosen.lodIndex;
                    if (resourceManager != nullptr) {
                        meshSlot = resourceManager->FindMeshReadOnly(activeMeshHandle);
                        matSlot  = resourceManager->FindMaterialInstanceReadOnly(activeMaterialHandle);
                        const auto isReady = [](const MeshResourceSlot *m, const MaterialInstanceSlot *t) noexcept {
                            return m != nullptr && m->vertexBuffer.IsValid() && t != nullptr && t->state != ResidencyState::EVICTING;
                        };
                        if (!isReady(meshSlot, matSlot)) {
                            bool       foundFallback = false;
                            const auto tryCandidate  = [&](size_t idx) -> bool {
                                const auto &cand  = object.lodChain[idx];
                                const auto *mSlot = resourceManager->FindMeshReadOnly(cand.meshHandle);
                                const auto *tSlot = resourceManager->FindMaterialInstanceReadOnly(cand.materialHandle);
                                if (!isReady(mSlot, tSlot)) {
                                    return false;
                                }
                                activeMeshBinding     = cand.mesh;
                                activeMaterialBinding = cand.material;
                                activeMeshHandle      = cand.meshHandle;
                                activeMaterialHandle  = cand.materialHandle;
                                activeSubMesh         = cand.subMesh;
                                lod                   = cand.lodIndex;
                                meshSlot              = mSlot;
                                matSlot               = tSlot;
                                return true;
                            };
                            for (size_t tryIdx = selectedIdx; tryIdx-- > 0u;) {
                                if (tryCandidate(tryIdx)) {
                                    foundFallback = true;
                                    break;
                                }
                            }
                            if (!foundFallback) {
                                for (size_t tryIdx = selectedIdx + 1u; tryIdx < object.lodChain.size(); ++tryIdx) {
                                    if (tryCandidate(tryIdx)) {
                                        break;
                                    }
                                }
                            }
                        }
                    }
                } else if (meshSlot != nullptr && meshSlot->lods.size() > 1u) {
                    for (int32_t i = static_cast<int32_t>(meshSlot->lods.size()) - 1; i >= 0; --i) {
                        if (meshSlot->lods[static_cast<size_t>(i)].screenSizeThreshold >= screenSize) {
                            lod = static_cast<uint32_t>(i);
                            break;
                        }
                    }
                } else if (object.selectedMesh && !object.selectedMesh->metadata.lodDistances.empty()) {
                    const auto &lods = object.selectedMesh->metadata.lodDistances;
                    lod              = static_cast<uint32_t>(std::upper_bound(lods.begin(), lods.end(), distance) - lods.begin());
                }

                const bool hasLegacyResolved = (object.selectedMesh != nullptr && object.selectedMaterial != nullptr);
                const bool hasDirectHandles  = resourceManager != nullptr && activeMeshHandle.IsValid() && activeMaterialHandle.IsValid();
                if (!hasLegacyResolved && !hasDirectHandles)
                    return;
                if (!hasLegacyResolved && (!meshSlot || !meshSlot->vertexBuffer.IsValid() || !matSlot || matSlot->state == ResidencyState::EVICTING))
                    return;

                if (object.lodChain.empty() && object.selectedMesh) {
                    const auto &sectionCounts = object.selectedMesh->metadata.lodSectionCounts;
                    if (object.selectedMesh->resource != object.mesh.resource && lod < sectionCounts.size() &&
                        activeSubMesh >= sectionCounts[lod]) {
                        // Fallback revision lacks this newly added subMesh; defer until desired mesh uploads.
                        return;
                    }
                }

                uint32_t skinIdx = UINT32_MAX;
                if (object.skinning) {
                    const auto found = skinning.find(object.skinning.get());
                    if (found == skinning.end()) {
                        context.Fail("Skinning snapshot is not owned by the prepared frame");
                        return;
                    }
                    skinIdx = found->second;
                }
                uint32_t instIdx = UINT32_MAX;
                if (object.instances) {
                    const auto found = instances.find(object.instances.get());
                    if (found == instances.end()) {
                        context.Fail("Instance snapshot is not owned by the prepared frame");
                        return;
                    }
                    instIdx = found->second;
                }

                const bool isVisible = !object.worldBounds || Visible(*object.worldBounds, rasterClip);
                if (isVisible || object.castShadow) {
                    const uint32_t localObjIdx = static_cast<uint32_t>(bucket.objects.size());
                    PreparedObjectData objData;
                    objData.entity        = {view.scene, id};
                    objData.world         = object.world;
                    objData.worldBounds   = object.worldBounds;
                    objData.temporalReset = object.temporalReset;
                    objData.subMesh       = activeSubMesh;
                    if (!object.lodChain.empty() && activeMeshBinding.resource.product) {
                        objData.meshResource = activeMeshBinding.resource;
                    } else if (object.selectedMesh) {
                        objData.meshResource = object.selectedMesh->resource;
                    } else if (meshSlot) {
                        objData.meshResource = {meshSlot->assetKey, meshSlot->revision, meshSlot->usageVariant, meshSlot->deviceEpoch};
                    }
                    if (!object.lodChain.empty() && activeMaterialBinding.resource.product) {
                        objData.materialResource = activeMaterialBinding.resource;
                    } else if (object.selectedMaterial) {
                        objData.materialResource = object.selectedMaterial->resource;
                    } else if (matSlot) {
                        objData.materialResource = {matSlot->assetKey, matSlot->revision, matSlot->usageVariant, matSlot->deviceEpoch};
                    }
                    bucket.objects.push_back(std::move(objData));

                    uint32_t flags = PREPARED_DRAW_NONE;
                    if (skinIdx != UINT32_MAX)
                        flags |= PREPARED_DRAW_SKINNED;
                    if (instIdx != UINT32_MAX)
                        flags |= PREPARED_DRAW_INSTANCED;
                    if (object.castShadow)
                        flags |= PREPARED_DRAW_CAST_SHADOW;
                    if (object.receiveShadow)
                        flags |= PREPARED_DRAW_RECEIVE_SHADOW;
                    if (matSlot) {
                        if (matSlot->surfaceFacts.coverage == SceneSurfaceCoverage::MASKED)
                            flags |= PREPARED_DRAW_ALPHA_MASKED;
                        if (matSlot->surfaceFacts.coverage == SceneSurfaceCoverage::TRANSPARENT)
                            flags |= PREPARED_DRAW_TRANSPARENT;
                        if (matSlot->surfaceFacts.standardDepth)
                            flags |= PREPARED_DRAW_DEPTH_WRITE;
                    }

                    PreparedDrawItem item;
                    item.entityIndex      = id.index;
                    item.entityGeneration = id.generation;
                    item.mesh             = activeMeshHandle;
                    item.material         = activeMaterialHandle;
                    item.subMeshIndex     = activeSubMesh;
                    item.lodIndex         = lod;
                    item.objectIndex      = localObjIdx;
                    item.auxIndex         = skinIdx != UINT32_MAX ? skinIdx : instIdx;
                    item.drawFlags        = flags;
                    item.sortDepth        = static_cast<float>(distance);

                    if (object.castShadow)
                        pushShadowItem(item);
                    if (isVisible)
                        pushDrawItem(item);
                }

                if (hasLegacyResolved) {
                    const RenderResourceBinding legacyMesh =
                        !object.lodChain.empty() ? activeMeshBinding : RenderResourceBinding{object.selectedMesh->resource, object.mesh.bindingRevision};
                    const RenderResourceBinding legacyMat =
                        !object.lodChain.empty() ? activeMaterialBinding
                                                 : RenderResourceBinding{object.selectedMaterial->resource, object.material.bindingRevision};
                    PreparedDrawPacket draw{{view.scene, id}, object.world, legacyMesh, legacyMat};
                    draw.lod           = lod;
                    draw.tags          = object.tags;
                    draw.subMesh       = activeSubMesh;
                    draw.worldBounds   = object.worldBounds;
                    draw.receiveShadow = object.receiveShadow;
                    draw.temporalReset = object.temporalReset;
                    draw.skinning      = skinIdx;
                    draw.instances     = instIdx;
                    if (object.castShadow)
                        bucket.shadowCasters.push_back(draw);
                    if (isVisible)
                        bucket.draws.push_back(draw);
                }

                if (sceneGeometry) {
                    RenderResourceBinding giMesh;
                    RenderResourceBinding giMat;
                    uint32_t              giSubMesh = activeSubMesh;
                    if (!object.lodChain.empty()) {
                        const auto &lod0 = object.lodChain.front();
                        giMesh           = lod0.mesh;
                        giMat            = lod0.material;
                        giSubMesh        = lod0.subMesh;
                        if (!giMesh.resource.product && resourceManager != nullptr) {
                            if (const auto *m0 = resourceManager->FindMeshReadOnly(lod0.meshHandle)) {
                                giMesh.resource = {m0->assetKey, m0->revision, m0->usageVariant, m0->deviceEpoch};
                            }
                        }
                        if (!giMat.resource.product && resourceManager != nullptr) {
                            if (const auto *t0 = resourceManager->FindMaterialInstanceReadOnly(lod0.materialHandle)) {
                                giMat.resource = {t0->assetKey, t0->revision, t0->usageVariant, t0->deviceEpoch};
                            }
                        }
                    } else {
                        if (object.selectedMesh) {
                            giMesh = {object.selectedMesh->resource, object.mesh.bindingRevision};
                        } else if (meshSlot) {
                            giMesh = {{meshSlot->assetKey, meshSlot->revision, meshSlot->usageVariant, meshSlot->deviceEpoch},
                                      object.mesh.bindingRevision};
                        }
                        if (object.selectedMaterial) {
                            giMat = {object.selectedMaterial->resource, object.material.bindingRevision};
                        } else if (matSlot) {
                            giMat = {{matSlot->assetKey, matSlot->revision, matSlot->usageVariant, matSlot->deviceEpoch},
                                     object.material.bindingRevision};
                        }
                    }
                    if (!giMesh.resource.product) {
                        if (activeMeshBinding.resource.product) {
                            giMesh = activeMeshBinding;
                        } else if (meshSlot) {
                            giMesh = {{meshSlot->assetKey, meshSlot->revision, meshSlot->usageVariant, meshSlot->deviceEpoch},
                                      activeMeshBinding.bindingRevision};
                        }
                    }
                    if (!giMat.resource.product) {
                        if (activeMaterialBinding.resource.product) {
                            giMat = activeMaterialBinding;
                        } else if (matSlot) {
                            giMat = {{matSlot->assetKey, matSlot->revision, matSlot->usageVariant, matSlot->deviceEpoch},
                                     activeMaterialBinding.bindingRevision};
                        }
                    }
                    if (giMesh.resource.product && giMat.resource.product) {
                        PreparedDrawPacket geometry{{view.scene, id}, object.world, giMesh, giMat};
                        geometry.lod           = 0u;
                        geometry.tags          = object.tags;
                        geometry.subMesh       = giSubMesh;
                        geometry.worldBounds   = object.worldBounds;
                        geometry.receiveShadow = object.receiveShadow;
                        geometry.temporalReset = object.temporalReset;
                        geometry.skinning      = skinIdx;
                        geometry.instances     = instIdx;
                        bucket.sceneGeometry.push_back(std::move(geometry));
                    }
                }
            });
        }

        void ExtractViewLights(const FrozenPrepareContext &context,
                               const ViewDesc             &view,
                               const Matrix4              &clip,
                               bool                        sceneGeometry,
                               PreparedViewChunkBuckets   &viewBuckets)
        {
            const size_t chunkIndex = context.Chunk() ? context.Chunk()->index : 0u;
            if (chunkIndex >= viewBuckets.lightChunks.size()) {
                context.Fail("View light chunk index out of range");
                return;
            }
            auto &bucket = viewBuckets.lightChunks[chunkIndex];
            bucket.lights.clear();
            bucket.sceneLights.clear();
            context.Read<PreparedLight>(view.scene).ForEach([&](RenderEntityId id, const PreparedLight &data) {
                if (!data.valid) {
                    context.Fail("View extraction requires published light data");
                    return;
                }
                const auto &object = data.value;
                if (!(object.visibilityMask & view.visibilityMask))
                    return;
                const auto &light = object.light;
                if (sceneGeometry && light.intensity > 0 && (light.kind == RenderLightKind::DIRECTIONAL || object.lightBounds))
                    bucket.sceneLights.push_back(PreparedPointLight{{view.scene, id}, object.position, light});
                if ((light.kind == RenderLightKind::DIRECTIONAL && light.intensity > 0) || (object.lightBounds && Visible(*object.lightBounds, clip)))
                    bucket.lights.push_back(PreparedPointLight{{view.scene, id}, object.position, light});
            });
        }

        auto ResourceOrder(const RenderResourceKey &key)
        {
            return std::tuple{key.product, key.usageVariant, key.deviceEpoch, key.revision};
        }
        auto EntityOrder(RenderEntityRef id)
        {
            return std::tuple{id.scene.index, id.scene.generation, id.entity.index, id.entity.generation};
        }
        bool DrawLess(const PreparedDrawPacket &a, const PreparedDrawPacket &b)
        {
            return std::tuple{a.tags, ResourceOrder(a.material.resource), ResourceOrder(a.mesh.resource), a.lod, a.subMesh, EntityOrder(a.entity)} <
                   std::tuple{b.tags, ResourceOrder(b.material.resource), ResourceOrder(b.mesh.resource), b.lod, b.subMesh, EntityOrder(b.entity)};
        }

        enum class WorkKind : uint8_t { PREPARE_MESHES, PREPARE_LIGHTS, EXTRACT_VIEW_MESHES, EXTRACT_VIEW_LIGHTS };
    } // namespace

    std::variant<RendererError, PreparedSceneProgram>
    BuildPreparedSceneProgram(const FrozenCpuFrame                                       &frame,
                              std::shared_ptr<const std::vector<ResolvedResourceBinding>> resources,
                              size_t                                                      rowsPerChunk,
                              std::span<const SceneId>                                    paused,
                              std::span<const ViewportId>                                 geometryOutputs,
                              std::span<const ViewportId>                                 conservativeOutputs,
                              const RenderResourceManager                                *resourceManager)
    {
        if (!resources || !rowsPerChunk || rowsPerChunk > 65536)
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene preparation inputs or chunk size"};
        auto bindings = std::make_shared<Bindings>();
        bindings->reserve(resources->size());
        for (const auto &binding : *resources) {
            const auto &s = binding.subscriber;
            if (!s.entity.scene.IsValid() || !s.entity.entity.IsValid() ||
                (s.slot != ResourceBindingSlot::MESH && s.slot != ResourceBindingSlot::MATERIAL) ||
                !bindings->emplace(Key(s.entity, s.slot), binding).second ||
                (binding.selected &&
                 (!Compatible(binding.selected->resource, binding.desired) || !IsValidRenderResourceMetadata(binding.selected->metadata))))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid, duplicate or incompatible resource snapshot"};
        }
        PreparedSceneProgram program;
        program.frame.packetSequence = frame.Sequence();
        program.frame.resources      = std::move(resources);
        program.buckets              = std::make_shared<PreparedSceneBuckets>();
        program.buckets->sequence    = frame.Sequence();
        struct Work {
            WorkKind                kind = WorkKind::PREPARE_MESHES;
            SceneId                 scene;
            std::optional<ViewDesc> view;
            Matrix4                 clip;
            bool                    sceneGeometry = false;
            Matrix4                 rasterClip;
            size_t                  viewIndex = 0;
        };
        std::vector<Work>                                        work;
        std::unordered_map<const RenderSkinningData *, uint32_t> skinning;
        if (frame.Skinning()) {
            skinning.reserve(frame.Skinning()->size());
            for (uint32_t i = 0; i < frame.Skinning()->size(); ++i) {
                skinning.emplace((*frame.Skinning())[i].get(), i);
            }
        }
        std::unordered_map<const RenderInstanceData *, uint32_t> instances;
        if (frame.Instances()) {
            instances.reserve(frame.Instances()->size());
            for (uint32_t i = 0; i < frame.Instances()->size(); ++i) {
                instances.emplace((*frame.Instances())[i].get(), i);
            }
        }
        struct SceneProducers {
            SystemId meshes = 0;
            SystemId lights = 0;
        };
        std::map<std::pair<uint32_t, uint32_t>, SceneProducers> producers;
        for (SceneId scene : frame.Scenes()) {
            if (std::find(paused.begin(), paused.end(), scene) != paused.end())
                continue;
            const auto owner = SceneAccessOwner(scene);

            const SystemId meshId = work.size() + 1;
            SystemDesc     meshSys{meshId, "PrepareMeshes"};
            meshSys.accesses = {ComponentAccess<RenderTransform>("scene", owner, AccessMode::READ),
                                ComponentAccess<RenderVisibility>("scene", owner, AccessMode::READ),
                                ComponentAccess<SceneMeshComponent>("scene", owner, AccessMode::READ),
                                ComponentAccess<RenderSkinning>("scene", owner, AccessMode::READ),
                                ComponentAccess<RenderInstances>("scene", owner, AccessMode::READ),
                                ComponentAccess<PreparedMesh>("scene", owner, AccessMode::WRITE)};
            program.sceneSystems.push_back({meshId, scene});
            program.work.systems.push_back(std::move(meshSys));
            program.work.partitions.push_back({meshId, scene, rowsPerChunk});
            work.push_back({WorkKind::PREPARE_MESHES, scene, {}, {}});

            const SystemId lightId = work.size() + 1;
            SystemDesc     lightSys{lightId, "PrepareLights"};
            lightSys.accesses = {ComponentAccess<RenderTransform>("scene", owner, AccessMode::READ),
                                 ComponentAccess<RenderVisibility>("scene", owner, AccessMode::READ),
                                 ComponentAccess<RenderLight>("scene", owner, AccessMode::READ),
                                 ComponentAccess<PreparedLight>("scene", owner, AccessMode::WRITE)};
            program.sceneSystems.push_back({lightId, scene});
            program.work.systems.push_back(std::move(lightSys));
            program.work.partitions.push_back({lightId, scene, rowsPerChunk});
            work.push_back({WorkKind::PREPARE_LIGHTS, scene, {}, {}});

            producers.emplace(std::pair{scene.index, scene.generation}, SceneProducers{meshId, lightId});
        }
        for (const auto &input : frame.Views()) {
            const auto &view = input.view;
            const auto  prod = producers.find({view.desc.scene.index, view.desc.scene.generation});
            if (prod == producers.end())
                continue;
            const auto clip = view.desc.projection * view.desc.view;
            if (!std::all_of(std::begin(clip.v), std::end(clip.v), [](float v) { return std::isfinite(v); }))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "View projection overflows"};
            auto rasterClip = clip;
            if (std::ranges::find(conservativeOutputs, view.desc.output) != conservativeOutputs.end()) {
                const float side = float(std::min(input.outputExtent.width, input.outputExtent.height));
                if (input.outputExtentFinal && side == 0)
                    return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Temporal raster visibility requires a nonempty extent"};
                const float scale = input.outputExtentFinal ? side / (side + 2.f) : 0.f;
                for (size_t column = 0; column < 4; ++column) {
                    rasterClip.v[column * 4] *= scale;
                    rasterClip.v[column * 4 + 1] *= scale;
                }
            }
            const bool   geometry   = std::ranges::find(geometryOutputs, view.desc.output) != geometryOutputs.end();
            const size_t viewIndex  = program.frame.views.size();
            const size_t sceneRows  = frame.SceneEntityCount(view.desc.scene);
            const size_t chunkCount = sceneRows == 0 ? 1u : 1u + (sceneRows - 1u) / rowsPerChunk;
            PreparedViewData viewData;
            viewData.id            = view.id;
            viewData.view          = view.desc;
            viewData.sceneRevision = input.sceneRevision;
            viewData.skinning      = frame.Skinning();
            viewData.instances     = frame.Instances();
            program.frame.views.push_back(std::move(viewData));
            PreparedViewChunkBuckets viewBuckets;
            viewBuckets.meshChunks.resize(chunkCount);
            viewBuckets.lightChunks.resize(chunkCount);
            program.buckets->views.push_back(std::move(viewBuckets));

            const SystemId meshExtractId = work.size() + 1;
            SystemDesc     meshExtract{meshExtractId, "ExtractViewMeshes"};
            meshExtract.accesses = {ComponentAccess<PreparedMesh>("scene", SceneAccessOwner(view.desc.scene), AccessMode::READ)};
            meshExtract.after    = {prod->second.meshes};
            program.work.systems.push_back(std::move(meshExtract));
            program.work.partitions.push_back({meshExtractId, view.desc.scene, rowsPerChunk});
            program.viewSystems.push_back({meshExtractId, viewIndex});
            work.push_back({WorkKind::EXTRACT_VIEW_MESHES, view.desc.scene, view.desc, clip, geometry, rasterClip, viewIndex});

            const SystemId lightExtractId = work.size() + 1;
            SystemDesc     lightExtract{lightExtractId, "ExtractViewLights"};
            lightExtract.accesses = {ComponentAccess<PreparedLight>("scene", SceneAccessOwner(view.desc.scene), AccessMode::READ)};
            lightExtract.after    = {prod->second.lights};
            program.work.systems.push_back(std::move(lightExtract));
            program.work.partitions.push_back({lightExtractId, view.desc.scene, rowsPerChunk});
            program.viewSystems.push_back({lightExtractId, viewIndex});
            work.push_back({WorkKind::EXTRACT_VIEW_LIGHTS, view.desc.scene, view.desc, clip, geometry, rasterClip, viewIndex});
        }
        program.work.kernel = [work = std::move(work), bindings = std::move(bindings), skinning = std::move(skinning),
                               instances = std::move(instances), resourceManager, buckets = program.buckets](const FrozenPrepareContext &context) {
            const auto &item = work[context.Id() - 1];
            switch (item.kind) {
            case WorkKind::PREPARE_MESHES: PrepareMeshes(context, item.scene, *bindings, resourceManager); break;
            case WorkKind::PREPARE_LIGHTS: PrepareLights(context, item.scene); break;
            case WorkKind::EXTRACT_VIEW_MESHES:
                ExtractViewMeshes(context, *item.view, item.sceneGeometry, item.rasterClip, skinning, instances, resourceManager,
                                  buckets->views[item.viewIndex]);
                break;
            case WorkKind::EXTRACT_VIEW_LIGHTS:
                ExtractViewLights(context, *item.view, item.clip, item.sceneGeometry, buckets->views[item.viewIndex]);
                break;
            }
        };
        return program;
    }

    std::variant<RendererError, std::shared_ptr<const PreparedFrame>> CollectPreparedScene(const PreparedSceneProgram &program,
                                                                                           const PrepareResult        &result)
    {
        if (!result.Succeeded() || !program.buckets || program.buckets->sequence != program.frame.packetSequence ||
            program.buckets->views.size() != program.frame.views.size() ||
            (result.products && result.products->deferred.sourceSequence != program.frame.packetSequence))
            return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Preparation failed or belongs to a different frame"};
        auto frame = std::make_shared<PreparedFrame>(program.frame);
        for (size_t viewIdx = 0; viewIdx < frame->views.size(); ++viewIdx) {
            auto       &view   = frame->views[viewIdx];
            const auto &bucket = program.buckets->views[viewIdx];
            size_t      drawTotal = 0, shadowTotal = 0, geomTotal = 0, lightTotal = 0, sceneLightTotal = 0;
            size_t      podDrawTotal = 0, podShadowTotal = 0, objectTotal = 0;
            for (const auto &chunk : bucket.meshChunks) {
                drawTotal += chunk.draws.size();
                shadowTotal += chunk.shadowCasters.size();
                geomTotal += chunk.sceneGeometry.size();
                podDrawTotal += chunk.arenaDrawCount + chunk.fallbackDraws.size();
                podShadowTotal += chunk.arenaShadowCount + chunk.fallbackShadows.size();
                objectTotal += chunk.objects.size();
            }
            for (const auto &chunk : bucket.lightChunks) {
                lightTotal += chunk.lights.size();
                sceneLightTotal += chunk.sceneLights.size();
            }
            view.preparedDraws.reserve(podDrawTotal);
            view.preparedShadowCasters.reserve(podShadowTotal);
            view.preparedObjects.reserve(objectTotal);
            view.draws.reserve(drawTotal);
            view.shadowCasters.reserve(shadowTotal);
            view.sceneGeometry.reserve(geomTotal);
            view.lights.reserve(lightTotal);
            view.sceneLights.reserve(sceneLightTotal);

            // Merge strictly in ascending chunkIndex order for deterministic cross-thread output.
            for (const auto &chunk : bucket.meshChunks) {
                const uint32_t objBase = static_cast<uint32_t>(view.preparedObjects.size());
                view.preparedObjects.insert(view.preparedObjects.end(), chunk.objects.begin(), chunk.objects.end());

                const auto appendPod = [&](std::vector<PreparedDrawItem> &dst, std::span<const PreparedDrawItem> src) {
                    for (PreparedDrawItem item : src) {
                        item.objectIndex += objBase;
                        dst.push_back(item);
                    }
                };
                if (chunk.arenaDrawCount > 0u)
                    appendPod(view.preparedDraws, chunk.arenaDraws.subspan(0, chunk.arenaDrawCount));
                if (!chunk.fallbackDraws.empty())
                    appendPod(view.preparedDraws, chunk.fallbackDraws);

                if (chunk.arenaShadowCount > 0u)
                    appendPod(view.preparedShadowCasters, chunk.arenaShadows.subspan(0, chunk.arenaShadowCount));
                if (!chunk.fallbackShadows.empty())
                    appendPod(view.preparedShadowCasters, chunk.fallbackShadows);

                view.draws.insert(view.draws.end(), chunk.draws.begin(), chunk.draws.end());
                view.shadowCasters.insert(view.shadowCasters.end(), chunk.shadowCasters.begin(), chunk.shadowCasters.end());
                view.sceneGeometry.insert(view.sceneGeometry.end(), chunk.sceneGeometry.begin(), chunk.sceneGeometry.end());
            }
            for (const auto &chunk : bucket.lightChunks) {
                view.lights.insert(view.lights.end(), chunk.lights.begin(), chunk.lights.end());
                view.sceneLights.insert(view.sceneLights.end(), chunk.sceneLights.begin(), chunk.sceneLights.end());
            }
            std::sort(view.draws.begin(), view.draws.end(), DrawLess);
            std::sort(view.shadowCasters.begin(), view.shadowCasters.end(), DrawLess);
            std::sort(view.sceneGeometry.begin(), view.sceneGeometry.end(), DrawLess);
            std::sort(view.sceneLights.begin(), view.sceneLights.end(),
                      [](const auto &a, const auto &b) { return EntityOrder(a.entity) < EntityOrder(b.entity); });
            std::sort(view.lights.begin(), view.lights.end(),
                      [](const auto &a, const auto &b) { return EntityOrder(a.entity) < EntityOrder(b.entity); });
        }
        return std::shared_ptr<const PreparedFrame>(std::move(frame));
    }
} // namespace sky::aurora
