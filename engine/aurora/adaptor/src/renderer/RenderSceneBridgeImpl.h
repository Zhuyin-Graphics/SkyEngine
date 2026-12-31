#pragma once

#include <aurora/adaptor/components/EnvironmentComponent.h>
#include <aurora/adaptor/components/SkeletalMeshComponent.h>
#include <aurora/adaptor/renderer/RenderSceneBridge.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace sky::aurora {
    namespace detail {
        using BridgeEntityKey = std::tuple<Uuid, Uuid, uint32_t, uint32_t>;

        inline float MaxAxisScale(const Matrix4 &world)
        {
            const auto  axis = [](float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); };
            const float s    = std::max({axis(world.v[0], world.v[1], world.v[2]), axis(world.v[4], world.v[5], world.v[6]),
                                         axis(world.v[8], world.v[9], world.v[10])});
            return std::isfinite(s) && s > 1e-6f ? s : 1.f;
        }

        inline bool SameMeshSemantics(const std::optional<RenderMeshDesc> &a, const std::optional<RenderMeshDesc> &b)
        {
            if (a.has_value() != b.has_value())
                return false;
            if (!a)
                return true;
            if (a->mesh.resource != b->mesh.resource || a->material.resource != b->material.resource || a->meshHandle != b->meshHandle ||
                a->materialHandle != b->materialHandle || a->subMesh != b->subMesh || a->castShadow != b->castShadow ||
                a->receiveShadow != b->receiveShadow || a->lodChain.size() != b->lodChain.size()) {
                return false;
            }
            for (size_t i = 0; i < a->lodChain.size(); ++i) {
                const auto &la = a->lodChain[i];
                const auto &lb = b->lodChain[i];
                if (la.mesh.resource != lb.mesh.resource || la.material.resource != lb.material.resource || la.meshHandle != lb.meshHandle ||
                    la.materialHandle != lb.materialHandle || la.subMesh != lb.subMesh || la.lodIndex != lb.lodIndex ||
                    la.screenSizeThreshold != lb.screenSizeThreshold) {
                    return false;
                }
            }
            return true;
        }

        inline Matrix4 ActorWorldMatrix(Actor &actor)
        {
            const auto *transform = actor.GetComponent<TransformComponent>();
            return (transform != nullptr) ? transform->GetWorldMatrix() : RenderIdentityMatrix();
        }

        inline Vector3 LightDirection(const Matrix4 &world)
        {
            const Vector3 v{-world.v[8], -world.v[9], -world.v[10]};
            const float   length = std::sqrt((v.x * v.x) + (v.y * v.y) + (v.z * v.z));
            return length > 0.00001f ? v / length : Vector3{0, 0, -1};
        }

        inline bool ValidNormalMatrix(const Matrix4 &matrix)
        {
            const float determinant = matrix.Determinant();
            return std::isfinite(determinant) && determinant != 0.f &&
                   std::all_of(std::begin(matrix.v), std::end(matrix.v), [](float value) { return std::isfinite(value); });
        }
    } // namespace detail

    struct RenderSceneBridge::Impl final : IWorldEvent, ISceneComponentEvent {
        using Key = detail::BridgeEntityKey;

        struct SkeletalInstance {
            SkeletalMeshComponentData                     config;
            Uuid                                          generation = Uuid::Create();
            std::shared_ptr<const SceneSkeletalResources> resources;
            std::shared_ptr<const RenderSkinningData>     skinning;
            Matrix4                                       world = RenderIdentityMatrix();
        };

        struct Slot {
            RenderEntityRef    id;
            CreateRenderEntity state;
            uint64_t           revision = 0;
            bool               occupied = false, retiring = false, destroyQueued = false;
        };

        struct TransformWatch final : ITransformEvent {
            explicit TransformWatch(Actor *actor, ISceneBridgeObserver *&observer, std::set<Uuid> &dirtyActors)
                : observer(observer), dirtyActors(dirtyActors), actor(actor)
            {
                TransformEvent::Connect(actor, this);
            }
            ~TransformWatch()
            {
                TransformEvent::DisConnect(actor, this);
            }
            void OnTransformChanged(const Transform &, const Transform &) override
            {
                dirty = true;
                if (observer) {
                    observer->OnWorldStructureChanged();
                }
                dirtyActors.insert(actor->GetUuid());
            }
            const Matrix4 &Read()
            {
                if (dirty) {
                    matrix = detail::ActorWorldMatrix(*actor);
                    dirty  = false;
                }
                return matrix;
            }
            ISceneBridgeObserver *&observer;
            std::set<Uuid>        &dirtyActors;
            Actor                 *actor;
            bool                   dirty = true;
            Matrix4                matrix;
        };

        using AssetBindingTuple = std::pair<Uuid, Uuid>;
        struct ComponentRetentionEntry {
            AssetBindingTuple                                      binding;
            std::vector<std::shared_ptr<const SceneMeshResources>> resources;
        };
        using ComponentResourceMap = std::map<std::pair<Uuid, Uuid>, ComponentRetentionEntry>;

        struct ActorEvalResult {
            std::vector<Key>                                       emittedKeys;
            std::vector<std::shared_ptr<const SceneMeshResources>> retainedResources;
            std::map<Uuid, ComponentRetentionEntry>                componentResources;
            std::vector<SceneActorGeometryRecord>                  emittedGeometry;
            bool                                                   keepDirty = false;
        };

        Impl(RendererInfo value, std::shared_ptr<ISceneResourceSource> source, std::shared_ptr<SceneEntityIdAllocator> allocator);
        ~Impl();

        void RetireSlot(uint32_t index);
        void Remove(const Uuid &actor, const Uuid *component = nullptr);

        void OnActorAttached(Actor *actor) override;
        void OnActorDetached(Actor *actor) override;
        void OnSceneComponentChanged(ComponentBase &component, bool attached) override;

        void                         Bind(World *next);
        std::optional<RendererError> Upsert(FramePacket &packet, SceneId scene, const Key &key, CreateRenderEntity next);
        bool                         HasActiveComponentKeys(const Uuid &actorId, const Uuid &componentType) const;
        void                         PreservePendingComponent(FramePacket                &packet,
                                                              SceneId                     scene,
                                                              const Uuid                 &actorId,
                                                              const Uuid                 &componentType,
                                                              const AssetBindingTuple    &binding,
                                                              const Matrix4              &matrix,
                                                              const ComponentResourceMap &prevResources,
                                                              ActorEvalResult            &out);
        void                         FlushPendingDestroys(FramePacket &packet);
        std::optional<RendererError> Append(FramePacket &packet, SceneId scene, ViewportId output);

        // Defined in RenderSceneBridgeActorEval.cpp.
        std::shared_ptr<const SceneMeshResources>
        ResolveSkeletal(Actor &actor, const Uuid &type, const SkeletalMeshComponentData &config, const Matrix4 &matrix, CreateRenderEntity &state);
        void EvaluateActor(Actor                      &actor,
                           bool                        collectGeometry,
                           FramePacket                &packet,
                           SceneId                     scene,
                           const ComponentResourceMap &prevResources,
                           ActorEvalResult            &out);
        void EvaluateEnvironment(FramePacket &packet, ViewportId output);

        RendererInfo                                                               info;
        std::shared_ptr<ISceneResourceSource>                                      resources;
        std::shared_ptr<SceneEntityIdAllocator>                                    entityIds;
        bool                                                                       ownsEntityIds = false;
        ISceneBridgeObserver                                                      *observer      = nullptr;
        WorldPtr                                                                   world;
        std::optional<EnvironmentData>                                             retainedEnvironment;
        Uuid                                                                       environmentWorld, environmentActor;
        std::map<std::pair<Uuid, Uuid>, SkeletalInstance>                          skeletal;
        std::map<std::pair<Uuid, Uuid>, std::shared_ptr<const RenderInstanceData>> instancedBatches;
        uint64_t                                                                   nextInstanceBatchRevision = 0;
        SceneId                                                                    boundScene;
        std::map<Uuid, std::unique_ptr<TransformWatch>>                            watches;
        std::map<Key, uint32_t>                                                    active;
        std::vector<Slot>                                                          slots;
        std::vector<uint32_t>                                                      freeSlots;
        std::unordered_map<uint32_t, uint32_t>                                     entityIndexToSlot;
        std::vector<uint32_t>                                                      pendingDestroySlots;
        std::map<Uuid, std::vector<Key>>                                           actorKeys;
        std::map<Uuid, std::vector<std::shared_ptr<const SceneMeshResources>>>     actorMeshResources;
        ComponentResourceMap                                                       componentMeshResources;
        std::vector<std::shared_ptr<const SceneImageResources>>                    retainedEnvironmentImages;
        std::set<Uuid>                                                             dirtyActors;
        std::set<Uuid>                                                             detachedActors;
        std::set<Uuid>                                                             skeletalActors;
        std::set<Uuid>                                                             lodGroupActors;
        std::set<Uuid>                                                             directLightActors;
        std::set<Uuid>                                                             environmentActors;
        bool                                                                       fullSyncNeeded             = true;
        bool                                                                       lastHadObserver            = false;
        bool                                                                       lastHadLightProvider       = false;
        uint64_t                                                                   lastSyncedResourceRevision = 0;
        uint64_t                                                                   lastEvaluatedActorCount    = 0;
        Uuid                                                                       syncedWorldRuntimeId;
        std::vector<RendererError>                                                 issues;
    };

} // namespace sky::aurora
