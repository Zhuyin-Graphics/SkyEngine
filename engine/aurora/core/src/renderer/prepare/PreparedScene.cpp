//
// Created on 2026/10/16.
//

#include "prepare/PreparedScene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <tuple>
#include <unordered_map>

namespace sky::aurora {
    namespace {
        struct BindingKey {
            uint32_t            sceneIndex      = 0;
            uint32_t            sceneGeneration = 0;
            uint32_t            entityIndex     = 0;
            uint32_t            entityGeneration = 0;
            ResourceBindingSlot slot            = ResourceBindingSlot::MESH;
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

        void PrepareMeshes(const FrozenPrepareContext &context, SceneId scene, const Bindings &bindings)
        {
            context.Write<PreparedMesh, RenderTransform, RenderVisibility, RenderMesh, Optional<RenderSkinning>, Optional<RenderInstances>>(scene)
                .ForEachInvalidated(
                    [&](RenderEntityId id, const PreparedMesh &object) {
                        const auto &v = object.value;
                        return v.selectedMesh != Select(context, bindings, {scene, id}, ResourceBindingSlot::MESH, v.mesh) ||
                               v.selectedMaterial != Select(context, bindings, {scene, id}, ResourceBindingSlot::MATERIAL, v.material);
                    },
                    [&](RenderEntityId id, PreparedMesh::Value &object, const RenderTransform &transform, const RenderVisibility &visibility,
                        const RenderMesh &mesh, const RenderSkinning *skinning, const RenderInstances *instances) {
                        object.world            = transform.world;
                        object.mesh             = mesh.mesh;
                        object.material         = mesh.material;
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
                        object.worldBounds.reset();
                        if (object.skinning && object.instances) {
                            context.Fail("Render entity cannot combine skinning and instancing");
                            return;
                        }
                        if (object.skinning) {
                            if (mesh.mesh.resource.product != object.skinning->binding.mesh) {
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
                            } else if (object.selectedMesh && object.selectedMesh->metadata.bounds) {
                                AABB combined{Vector3{std::numeric_limits<float>::max()}, Vector3{-std::numeric_limits<float>::max()}};
                                for (const auto &instMatrix : object.instances->transforms) {
                                    const auto b = AABB::Transform(*object.selectedMesh->metadata.bounds, transform.world * instMatrix);
                                    combined.Merge(b);
                                }
                                object.worldBounds = combined;
                            }
                            if (object.worldBounds && !Finite(*object.worldBounds)) {
                                context.Fail("Transformed instanced bounds overflowed");
                            }
                        } else if (object.selectedMesh && object.selectedMesh->metadata.bounds) {
                            object.worldBounds = AABB::Transform(*object.selectedMesh->metadata.bounds, transform.world);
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
                               PreparedViewChunkBuckets                                       &viewBuckets)
        {
            const size_t chunkIndex = context.Chunk() ? context.Chunk()->index : 0u;
            if (chunkIndex >= viewBuckets.meshChunks.size()) {
                context.Fail("View mesh chunk index out of range");
                return;
            }
            auto &bucket = viewBuckets.meshChunks[chunkIndex];
            bucket.draws.clear();
            bucket.shadowCasters.clear();
            bucket.sceneGeometry.clear();
            context.Read<PreparedMesh>(view.scene).ForEach([&](RenderEntityId id, const PreparedMesh &data) {
                if (!data.valid) {
                    context.Fail("View extraction requires published mesh data");
                    return;
                }
                const auto &object = data.value;
                if (!(object.visibilityMask & view.visibilityMask))
                    return;
                if (!object.selectedMesh || !object.selectedMaterial || !(object.tags & view.drawTags))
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
                const auto  &lods     = object.selectedMesh->metadata.lodDistances;
                PreparedDrawPacket draw{{view.scene, id},
                                        object.world,
                                        {object.selectedMesh->resource, object.mesh.bindingRevision},
                                        {object.selectedMaterial->resource, object.material.bindingRevision}};
                draw.lod           = static_cast<uint32_t>(std::upper_bound(lods.begin(), lods.end(), distance) - lods.begin());
                const auto &sectionCounts = object.selectedMesh->metadata.lodSectionCounts;
                if (object.selectedMesh->resource != object.mesh.resource && draw.lod < sectionCounts.size() &&
                    object.subMesh >= sectionCounts[draw.lod]) {
                    // Fallback revision lacks this newly added subMesh; defer until desired mesh uploads.
                    return;
                }
                draw.tags          = object.tags;
                draw.subMesh       = object.subMesh;
                draw.worldBounds   = object.worldBounds;
                draw.receiveShadow = object.receiveShadow;
                draw.temporalReset = object.temporalReset;
                if (object.skinning) {
                    const auto found = skinning.find(object.skinning.get());
                    if (found == skinning.end()) {
                        context.Fail("Skinning snapshot is not owned by the prepared frame");
                        return;
                    }
                    draw.skinning = found->second;
                }
                if (object.instances) {
                    const auto found = instances.find(object.instances.get());
                    if (found == instances.end()) {
                        context.Fail("Instance snapshot is not owned by the prepared frame");
                        return;
                    }
                    draw.instances = found->second;
                }
                if (object.castShadow)
                    bucket.shadowCasters.push_back(draw);
                if (sceneGeometry) {
                    auto geometry = draw;
                    geometry.lod  = 0;
                    bucket.sceneGeometry.push_back(geometry);
                }
                if (!object.worldBounds || Visible(*object.worldBounds, rasterClip))
                    bucket.draws.push_back(draw);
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

    std::variant<RendererError, PreparedSceneProgram> BuildPreparedSceneProgram(const FrozenCpuFrame                                       &frame,
                                                                                std::shared_ptr<const std::vector<ResolvedResourceBinding>> resources,
                                                                                size_t                      rowsPerChunk,
                                                                                std::span<const SceneId>    paused,
                                                                                std::span<const ViewportId> geometryOutputs,
                                                                                std::span<const ViewportId> conservativeOutputs)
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
                                ComponentAccess<RenderMesh>("scene", owner, AccessMode::READ),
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
                // Native extent can change at acquire: keep its XY coverage until then.
                // Fixed outputs need one pixel on both axes, including rotated surfaces.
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
            program.frame.views.push_back({view.id, view.desc, input.sceneRevision, {}});
            program.frame.views.back().skinning  = frame.Skinning();
            program.frame.views.back().instances = frame.Instances();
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
                               instances = std::move(instances), buckets = program.buckets](const FrozenPrepareContext &context) {
            const auto &item = work[context.Id() - 1];
            switch (item.kind) {
            case WorkKind::PREPARE_MESHES: PrepareMeshes(context, item.scene, *bindings); break;
            case WorkKind::PREPARE_LIGHTS: PrepareLights(context, item.scene); break;
            case WorkKind::EXTRACT_VIEW_MESHES:
                ExtractViewMeshes(context, *item.view, item.sceneGeometry, item.rasterClip, skinning, instances, buckets->views[item.viewIndex]);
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
            for (const auto &chunk : bucket.meshChunks) {
                drawTotal += chunk.draws.size();
                shadowTotal += chunk.shadowCasters.size();
                geomTotal += chunk.sceneGeometry.size();
            }
            for (const auto &chunk : bucket.lightChunks) {
                lightTotal += chunk.lights.size();
                sceneLightTotal += chunk.sceneLights.size();
            }
            view.draws.reserve(drawTotal);
            view.shadowCasters.reserve(shadowTotal);
            view.sceneGeometry.reserve(geomTotal);
            view.lights.reserve(lightTotal);
            view.sceneLights.reserve(sceneLightTotal);
            // Merge strictly in ascending chunkIndex order for deterministic cross-thread output.
            for (const auto &chunk : bucket.meshChunks) {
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
