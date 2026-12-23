#include <aurora/adaptor/renderer/RenderSceneBridge.h>

#include "RenderSceneBridgeImpl.h"

#include <aurora/adaptor/components/CameraComponent.h>
#include <aurora/adaptor/components/DirectLightComponent.h>
#include <aurora/adaptor/renderer/ISceneLightInputProvider.h>
#include <framework/interface/Interface.h>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace sky::aurora {

    RenderSceneBridge::Impl::Impl(RendererInfo                            value,
                                  std::shared_ptr<ISceneResourceSource>   source,
                                  std::shared_ptr<SceneEntityIdAllocator> allocator)
        : info(value), resources(std::move(source)), entityIds(std::move(allocator))
    {
        if (!entityIds) {
            entityIds     = std::make_shared<SceneEntityIdAllocator>();
            ownsEntityIds = true;
        }
    }

    RenderSceneBridge::Impl::~Impl()
    {
        Bind(nullptr);
    }

    void RenderSceneBridge::Impl::RetireSlot(uint32_t index)
    {
        if (index < slots.size()) {
            slots[index].retiring = true;
            pendingDestroySlots.push_back(index);
        }
    }

    void RenderSceneBridge::Impl::DecrementResourceRef(const ResourceId &res)
    {
        const auto it = resourceRefCounts.find(res);
        if (it == resourceRefCounts.end()) {
            return;
        }
        if (it->second <= 1u) {
            resourceRefCounts.erase(it);
            zeroRefResources.insert(res);
        } else {
            --it->second;
        }
    }

    void RenderSceneBridge::Impl::ReplaceResourceSet(std::set<ResourceId> &current, std::set<ResourceId> next)
    {
        for (const auto &res : current) {
            if (!next.contains(res)) {
                DecrementResourceRef(res);
            }
        }
        for (const auto &res : next) {
            if (!current.contains(res)) {
                ++resourceRefCounts[res];
            }
        }
        current = std::move(next);
    }

    void RenderSceneBridge::Impl::ReplaceActorResources(const Uuid &actorId, std::set<ResourceId> next)
    {
        const auto it = actorResources.find(actorId);
        if (it == actorResources.end()) {
            if (!next.empty()) {
                for (const auto &res : next) {
                    ++resourceRefCounts[res];
                }
                actorResources.emplace(actorId, std::move(next));
            }
            return;
        }
        ReplaceResourceSet(it->second, std::move(next));
        if (it->second.empty()) {
            actorResources.erase(it);
        }
    }

    void RenderSceneBridge::Impl::ReplaceEnvironmentResources(std::set<ResourceId> next)
    {
        ReplaceResourceSet(environmentResources, std::move(next));
    }

    void RenderSceneBridge::Impl::Remove(const Uuid &actor, const Uuid *component)
    {
        if (environmentActor == actor && (!component || *component == TypeInfo<EnvironmentComponent>::RegisteredId()))
            retainedEnvironment.reset();
        if (!component || *component == TypeInfo<EnvironmentComponent>::RegisteredId())
            environmentActors.erase(actor);
        if (!component || *component == TypeInfo<SkeletalMeshComponent>::RegisteredId())
            skeletalActors.erase(actor);
        if (!component || *component == TypeInfo<DirectLightComponent>::RegisteredId())
            directLightActors.erase(actor);
        if (observer)
            observer->OnWorldStructureChanged();
        std::erase_if(skeletal, [&](const auto &item) { return item.first.first == actor && (!component || item.first.second == *component); });
        std::erase_if(instancedBatches, [&](const auto &item) { return item.first.first == actor && (!component || item.first.second == *component); });
        if (const auto keysIt = actorKeys.find(actor); keysIt != actorKeys.end()) {
            if (!component) {
                for (const auto &key : keysIt->second) {
                    if (const auto activeIt = active.find(key); activeIt != active.end()) {
                        RetireSlot(activeIt->second);
                        active.erase(activeIt);
                    }
                }
                actorKeys.erase(keysIt);
            } else {
                std::erase_if(keysIt->second, [&](const Key &key) {
                    if (std::get<1>(key) != *component) {
                        return false;
                    }
                    if (const auto activeIt = active.find(key); activeIt != active.end()) {
                        RetireSlot(activeIt->second);
                        active.erase(activeIt);
                    }
                    return true;
                });
                if (keysIt->second.empty()) {
                    actorKeys.erase(keysIt);
                }
            }
        }
        // Also retire any matching keys outside actorKeys (e.g. from prior full sync with extraActors).
        for (auto it = active.lower_bound(Key{actor, {}, 0, 0}); it != active.end() && std::get<0>(it->first) == actor;) {
            if (!component || std::get<1>(it->first) == *component) {
                RetireSlot(it->second);
                it = active.erase(it);
            } else {
                ++it;
            }
        }
        if (!component) {
            ReplaceActorResources(actor, {});
            dirtyActors.erase(actor);
            detachedActors.insert(actor);
        }
    }

    void RenderSceneBridge::Impl::OnActorAttached(Actor *actor)
    {
        if (observer)
            observer->OnWorldStructureChanged();
        const Uuid id = actor->GetUuid();
        detachedActors.erase(id);
        dirtyActors.insert(id);
        if (actor->GetComponent<EnvironmentComponent>() != nullptr)
            environmentActors.insert(id);
        if (actor->GetComponent<SkeletalMeshComponent>() != nullptr)
            skeletalActors.insert(id);
        if (actor->GetComponent<DirectLightComponent>() != nullptr)
            directLightActors.insert(id);
        if (!watches.contains(id)) {
            watches.emplace(id, std::make_unique<TransformWatch>(actor, observer, dirtyActors));
        }
    }

    void RenderSceneBridge::Impl::OnActorDetached(Actor *actor)
    {
        Remove(actor->GetUuid());
        watches.erase(actor->GetUuid());
    }

    void RenderSceneBridge::Impl::OnSceneComponentChanged(ComponentBase &component, bool attached)
    {
        if (observer)
            observer->OnWorldStructureChanged();
        if (auto *actor = component.GetActor()) {
            const Uuid id   = actor->GetUuid();
            const Uuid type = component.GetTypeId();
            if (!attached) {
                Remove(id, &type);
            } else {
                if (type == TypeInfo<EnvironmentComponent>::RegisteredId())
                    environmentActors.insert(id);
                else if (type == TypeInfo<SkeletalMeshComponent>::RegisteredId())
                    skeletalActors.insert(id);
                else if (type == TypeInfo<DirectLightComponent>::RegisteredId())
                    directLightActors.insert(id);
            }
            dirtyActors.insert(id);
        }
    }

    void RenderSceneBridge::Impl::Bind(World *next)
    {
        if (world.Get() == next) {
            return;
        }
        if (world) {
            WorldEvent::DisConnect(world.Get(), this);
            Event<ISceneComponentEvent>::DisConnect(world.Get(), this);
        }
        retainedEnvironment.reset();
        environmentWorld = {};
        environmentActor = {};
        skeletal.clear();
        instancedBatches.clear();
        watches.clear();
        for (const auto &[key, index] : active) {
            RetireSlot(index);
        }
        active.clear();
        actorKeys.clear();
        actorResources.clear();
        environmentResources.clear();
        resourceRefCounts.clear();
        zeroRefResources.clear();
        dirtyActors.clear();
        detachedActors.clear();
        skeletalActors.clear();
        directLightActors.clear();
        environmentActors.clear();
        fullSyncNeeded             = true;
        lastHasExtraActors         = false;
        lastHadLightProvider       = false;
        lastSyncedResourceRevision = 0;
        syncedWorldRuntimeId       = {};
        world                      = next;
        if (observer) {
            observer->OnWorldBound(next);
        }
        if (world) {
            syncedWorldRuntimeId = world->GetRuntimeId();
            WorldEvent::Connect(world.Get(), this);
            Event<ISceneComponentEvent>::Connect(world.Get(), this);
            for (const auto &actor : world->GetActors()) {
                OnActorAttached(actor.get());
            }
        }
    }

    std::optional<RendererError> RenderSceneBridge::Impl::Upsert(FramePacket &packet, SceneId scene, const Key &key, CreateRenderEntity next)
    {
        if (!IsValidCreateRenderEntity(next)) {
            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene component contains invalid render values"};
        }
        const auto found = active.find(key);
        if (found != active.end()) {
            auto      &slot              = slots[found->second];
            const bool transformChanged  = !std::equal(std::begin(slot.state.world.v), std::end(slot.state.world.v), std::begin(next.world.v));
            const bool visibilityChanged = slot.state.visibility != next.visibility;
            const bool meshChanged       = !detail::SameMeshSemantics(slot.state.mesh, next.mesh);
            const bool skinningChanged   = slot.state.skinning != next.skinning;
            const bool instancesChanged  = slot.state.instances != next.instances;
            const bool lightChanged      = slot.state.light != next.light;
            if (!transformChanged && !visibilityChanged && !meshChanged && !skinningChanged && !instancesChanged && !lightChanged)
                return {};
            if (slot.revision >= UINT64_MAX - 7) {
                return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Scene binding revision exhausted"};
            }
            if (transformChanged) {
                ++slot.revision;
                slot.state.world = next.world;
                packet.commands.emplace_back(SetRenderTransform{.id = slot.id, .world = next.world, .revision = slot.revision});
            }
            if (visibilityChanged) {
                ++slot.revision;
                slot.state.visibility = next.visibility;
                packet.commands.emplace_back(SetRenderVisibility{.id = slot.id, .visibility = next.visibility, .revision = slot.revision});
            }
            if (meshChanged) {
                ++slot.revision;
                if (next.mesh) {
                    next.mesh->mesh.bindingRevision = next.mesh->material.bindingRevision = slot.revision + 1;
                    slot.state.mesh                                                      = next.mesh;
                    packet.commands.emplace_back(SetRenderMesh{.id = slot.id, .mesh = *next.mesh, .revision = slot.revision});
                } else {
                    slot.state.mesh.reset();
                    packet.commands.emplace_back(RemoveRenderMesh{.id = slot.id, .revision = slot.revision});
                }
            }
            if (skinningChanged) {
                ++slot.revision;
                if (next.skinning) {
                    slot.state.skinning = next.skinning;
                    packet.commands.emplace_back(SetRenderSkinning{.id = slot.id, .skinning = next.skinning, .revision = slot.revision});
                } else {
                    slot.state.skinning.reset();
                    packet.commands.emplace_back(RemoveRenderSkinning{.id = slot.id, .revision = slot.revision});
                }
            }
            if (instancesChanged) {
                ++slot.revision;
                if (next.instances) {
                    slot.state.instances = next.instances;
                    packet.commands.emplace_back(SetRenderInstances{.id = slot.id, .instances = next.instances, .revision = slot.revision});
                } else {
                    slot.state.instances.reset();
                    packet.commands.emplace_back(RemoveRenderInstances{.id = slot.id, .revision = slot.revision});
                }
            }
            if (lightChanged) {
                ++slot.revision;
                if (next.light) {
                    slot.state.light = next.light;
                    packet.commands.emplace_back(SetRenderLight{.id = slot.id, .light = *next.light, .revision = slot.revision});
                } else {
                    slot.state.light.reset();
                    packet.commands.emplace_back(RemoveRenderLight{.id = slot.id, .revision = slot.revision});
                }
            }
            return {};
        }
        const auto allocated = entityIds->Allocate();
        if (!allocated) {
            return RendererError{.code = RendererErrorCode::OUT_OF_MEMORY, .message = "Scene bridge entity index space exhausted"};
        }
        size_t slotIndex = slots.size();
        while (!freeSlots.empty()) {
            const uint32_t candidate = freeSlots.back();
            freeSlots.pop_back();
            if (candidate < slots.size() && !slots[candidate].occupied) {
                slotIndex = candidate;
                break;
            }
        }
        if (slotIndex == slots.size()) {
            slots.emplace_back();
        }
        auto &slot    = slots[slotIndex];
        slot.id       = {.scene = scene, .entity = *allocated};
        slot.occupied = true;
        slot.retiring = slot.destroyQueued = false;
        slot.revision                      = 0;
        if (next.mesh) {
            next.mesh->mesh.bindingRevision = next.mesh->material.bindingRevision = 1;
        }
        next.id                                  = slot.id;
        slot.state                               = next;
        entityIndexToSlot[allocated->index]      = static_cast<uint32_t>(slotIndex);
        active.emplace(key, static_cast<uint32_t>(slotIndex));
        packet.commands.emplace_back(std::move(next));
        return {};
    }

    void RenderSceneBridge::Impl::FlushPendingDestroys(FramePacket &packet)
    {
        for (const uint32_t idx : pendingDestroySlots) {
            if (idx < slots.size()) {
                auto &slot = slots[idx];
                if (slot.occupied && slot.retiring && !slot.destroyQueued) {
                    packet.commands.emplace_back(DestroyRenderEntity{slot.id});
                    slot.destroyQueued = true;
                }
            }
        }
        pendingDestroySlots.clear();
    }

    void RenderSceneBridge::Impl::FlushZeroRefResources(FramePacket &packet)
    {
        for (const auto &resId : zeroRefResources) {
            if (resourceRefCounts.contains(resId)) {
                continue;
            }
            if (const auto it = published.find(resId); it != published.end()) {
                packet.releasedResources.push_back(it->second);
                published.erase(it);
            }
        }
        zeroRefResources.clear();
    }

    std::optional<RendererError>
    RenderSceneBridge::Impl::Append(FramePacket &packet, SceneId scene, ViewportId output, std::span<Actor *const> extraActors)
    {
        issues.clear();
        lastEvaluatedActorCount = 0;
        if (!scene.IsValid() || (packet.sequence == 0u) || (info.deviceEpoch == 0u) || !resources) {
            return RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                 .message = "Scene bridge requires a scene, packet sequence and resource source"};
        }
        if (boundScene.IsValid() && boundScene != scene) {
            return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene bridge cannot change renderer scene while alive"};
        }
        boundScene = scene;

        const uint64_t sourceRevision   = resources->Revision();
        const bool     hasExtraActors   = !extraActors.empty();
        const bool     hasObserver      = observer != nullptr;
        const bool     hasLightProvider = Interface<ISceneLightInputProvider>::Get()->GetApi() != nullptr;
        const bool     worldReset       = world && world->GetRuntimeId() != syncedWorldRuntimeId;
        if (worldReset) {
            syncedWorldRuntimeId = world->GetRuntimeId();
        }
        const bool doFullSync = fullSyncNeeded || worldReset || hasExtraActors || lastHasExtraActors ||
                                sourceRevision != lastSyncedResourceRevision || hasObserver != lastHadObserver;

        if (doFullSync) {
            if (observer) {
                observer->OnFullSyncBegin(sourceRevision);
            }
            std::set<Key> seen;
            actorKeys.clear();
            actorResources.clear();
            environmentResources.clear();
            resourceRefCounts.clear();
            zeroRefResources.clear();
            skeletalActors.clear();
            directLightActors.clear();
            environmentActors.clear();
            std::set<Uuid> nextDirtyActors;

            if (world) {
                const auto &worldActors = world->GetActors();
                for (size_t index = 0; index < worldActors.size() + extraActors.size(); ++index) {
                    const bool inWorld = index < worldActors.size();
                    auto      *actor   = inWorld ? worldActors[index].get() : extraActors[index - worldActors.size()];
                    if (!actor)
                        return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene bridge requires a valid extra actor"};
                    ++lastEvaluatedActorCount;
                    ActorEvalResult eval;
                    EvaluateActor(*actor, inWorld, observer != nullptr, packet, scene, eval);
                    for (const auto &key : eval.emittedKeys) {
                        seen.insert(key);
                    }
                    if (inWorld) {
                        const Uuid actorId = actor->GetUuid();
                        if (!eval.emittedKeys.empty()) {
                            actorKeys.emplace(actorId, std::move(eval.emittedKeys));
                        }
                        if (!eval.emittedResources.empty()) {
                            for (const auto &resId : eval.emittedResources) {
                                ++resourceRefCounts[resId];
                            }
                            actorResources.emplace(actorId, std::move(eval.emittedResources));
                        }
                        if (eval.keepDirty) {
                            nextDirtyActors.insert(actorId);
                        }
                        if (observer) {
                            for (auto &record : eval.emittedGeometry) {
                                observer->OnFullSyncRecord(std::move(record));
                            }
                        }
                    } else {
                        for (const auto &resId : eval.emittedResources) {
                            ++resourceRefCounts[resId];
                        }
                    }
                }
            }
            if (observer) {
                observer->OnFullSyncEnd();
            }
            EvaluateEnvironment(packet, output);
            std::erase_if(active, [&](const auto &item) {
                if (seen.contains(item.first)) {
                    return false;
                }
                RetireSlot(item.second);
                return true;
            });
            FlushPendingDestroys(packet);
            std::erase_if(published, [&](const auto &item) {
                if (resourceRefCounts.contains(item.first)) {
                    return false;
                }
                packet.releasedResources.push_back(item.second);
                return true;
            });
            zeroRefResources.clear();
            dirtyActors                = std::move(nextDirtyActors);
            detachedActors.clear();
            fullSyncNeeded             = false;
            lastHasExtraActors         = hasExtraActors;
            lastHadObserver            = hasObserver;
            lastHadLightProvider       = hasLightProvider;
            lastSyncedResourceRevision = sourceRevision;
            return {};
        }

        // Incremental O(N_dirty) path: only evaluate dirty, skeletal, or provider-driven directional light actors.
        std::set<Uuid> toEvaluate = std::move(dirtyActors);
        dirtyActors.clear();
        for (const auto &id : skeletalActors) {
            toEvaluate.insert(id);
        }
        if (hasLightProvider || lastHadLightProvider) {
            for (const auto &id : directLightActors) {
                toEvaluate.insert(id);
            }
        }
        std::set<Uuid> removedActors = std::move(detachedActors);
        detachedActors.clear();
        for (const auto &actorId : removedActors) {
            toEvaluate.erase(actorId);
        }

        if (observer) {
            observer->OnIncrementalSyncBegin(sourceRevision);
            for (const auto &actorId : removedActors) {
                observer->OnIncrementalActorRemoved(actorId);
            }
        }

        std::set<Uuid> nextDirtyActors;
        if (world) {
            for (const auto &actorId : toEvaluate) {
                Actor *actor = world->GetActorByUuid(actorId);
                if (!actor) {
                    if (observer && removedActors.insert(actorId).second) {
                        observer->OnIncrementalActorRemoved(actorId);
                    }
                    continue;
                }
                ++lastEvaluatedActorCount;
                ActorEvalResult eval;
                EvaluateActor(*actor, true, observer != nullptr, packet, scene, eval);
                if (eval.keepDirty) {
                    nextDirtyActors.insert(actorId);
                }
                // Reconcile RenderEntity keys for this actor.
                if (const auto prevKeysIt = actorKeys.find(actorId); prevKeysIt != actorKeys.end()) {
                    for (const auto &oldKey : prevKeysIt->second) {
                        if (std::ranges::find(eval.emittedKeys, oldKey) == eval.emittedKeys.end()) {
                            if (const auto activeIt = active.find(oldKey); activeIt != active.end()) {
                                RetireSlot(activeIt->second);
                                active.erase(activeIt);
                            }
                        }
                    }
                }
                if (eval.emittedKeys.empty()) {
                    actorKeys.erase(actorId);
                } else {
                    actorKeys[actorId] = std::move(eval.emittedKeys);
                }
                ReplaceActorResources(actorId, std::move(eval.emittedResources));
                if (observer) {
                    observer->OnIncrementalActorRecords(actorId, eval.emittedGeometry);
                }
            }
        }

        if (observer && observer->OnIncrementalSyncEnd()) {
            fullSyncNeeded = true;
        }

        EvaluateEnvironment(packet, output);
        FlushPendingDestroys(packet);
        FlushZeroRefResources(packet);
        dirtyActors                = std::move(nextDirtyActors);
        lastHasExtraActors         = hasExtraActors;
        lastHadObserver            = hasObserver;
        lastHadLightProvider       = hasLightProvider;
        lastSyncedResourceRevision = sourceRevision;
        return {};
    }

    RenderSceneBridge::RenderSceneBridge(RendererInfo                            info,
                                         std::shared_ptr<ISceneResourceSource>   resources,
                                         std::shared_ptr<SceneEntityIdAllocator> entityIds)
        : impl(std::make_unique<Impl>(info, std::move(resources), std::move(entityIds)))
    {
    }

    RenderSceneBridge::~RenderSceneBridge() = default;

    void RenderSceneBridge::SetWorld(World *world)
    {
        impl->Bind(world);
    }

    void RenderSceneBridge::SetObserver(ISceneBridgeObserver *observer)
    {
        impl->observer       = observer;
        impl->fullSyncNeeded = true;
    }

    std::vector<RenderEntityRef> RenderSceneBridge::Entities(std::span<const Uuid> actors) const
    {
        std::vector<RenderEntityRef> result;
        for (const auto &actor : actors) {
            auto it = impl->active.lower_bound(Impl::Key{actor, {}, 0, 0});
            for (; it != impl->active.end() && std::get<0>(it->first) == actor; ++it) {
                const auto &slot = impl->slots[it->second];
                if (!slot.occupied || slot.retiring || slot.destroyQueued)
                    continue;
                if (std::ranges::find(result, slot.id) == result.end())
                    result.push_back(slot.id);
            }
        }
        return result;
    }

    std::vector<RenderSceneBridge::LiveEntityEntry> RenderSceneBridge::LiveEntities(std::span<const Uuid> actors) const
    {
        std::vector<LiveEntityEntry> result;
        for (const auto &actor : actors) {
            auto it = impl->active.lower_bound(Impl::Key{actor, {}, 0, 0});
            for (; it != impl->active.end() && std::get<0>(it->first) == actor; ++it) {
                const auto &slot = impl->slots[it->second];
                if (!slot.occupied || slot.retiring || slot.destroyQueued)
                    continue;
                result.push_back({slot.id, std::get<1>(it->first), std::get<2>(it->first)});
            }
        }
        return result;
    }

    std::optional<RendererError> RenderSceneBridge::Append(FramePacket &packet, SceneId scene, ViewportId output, std::span<Actor *const> extraActors)
    {
        return impl->Append(packet, scene, output, extraActors);
    }

    const std::vector<RendererError> &RenderSceneBridge::GetIssues() const
    {
        return impl->issues;
    }

    uint64_t RenderSceneBridge::LastAppendEvaluatedActorCount() const
    {
        return impl->lastEvaluatedActorCount;
    }

    void RenderSceneBridge::OnEvent(const RendererEvent &event)
    {
        if (std::holds_alternative<RendererStopped>(event)) {
            impl->Bind(nullptr);
            impl->slots.clear();
            impl->freeSlots.clear();
            impl->entityIndexToSlot.clear();
            impl->pendingDestroySlots.clear();
            impl->published.clear();
            impl->boundScene = {};
            if (impl->ownsEntityIds) {
                impl->entityIds->Reset();
            }
            return;
        }
        if (const auto *destroyed = std::get_if<EntityDestroyed>(&event)) {
            if (const auto found = impl->entityIndexToSlot.find(destroyed->entity.entity.index); found != impl->entityIndexToSlot.end()) {
                const uint32_t slotIndex = found->second;
                if (slotIndex < impl->slots.size()) {
                    auto &slot = impl->slots[slotIndex];
                    if (slot.occupied && slot.retiring && slot.destroyQueued && slot.id == destroyed->entity) {
                        slot.occupied = false;
                        impl->entityIndexToSlot.erase(found);
                        impl->freeSlots.push_back(slotIndex);
                        impl->entityIds->Release(destroyed->entity.entity);
                    }
                }
            }
        }
        if (const auto *destroyed = std::get_if<SceneDestroyed>(&event); (destroyed != nullptr) && destroyed->scene == impl->boundScene) {
            impl->Bind(nullptr);
            impl->slots.clear();
            impl->freeSlots.clear();
            impl->entityIndexToSlot.clear();
            impl->pendingDestroySlots.clear();
            impl->published.clear();
            impl->boundScene = {};
            if (impl->ownsEntityIds) {
                impl->entityIds->Reset();
            }
        }
        if (const auto *failure = std::get_if<ResourceStateChanged>(&event); (failure != nullptr) && failure->state == RenderResourceState::FAILED) {
            impl->issues.push_back(failure->error);
        }
    }

    std::optional<ViewDesc> RenderSceneBridge::Camera(SceneId scene, ViewportId output, Extent2D extent) const
    {
        if (!impl->world || (extent.width == 0u) || (extent.height == 0u)) {
            return {};
        }
        for (const auto &actor : impl->world->GetActors()) {
            const auto *camera = actor->GetComponent<CameraComponent>();
            if (camera == nullptr) {
                continue;
            }
            const auto &data = camera->GetData();
            if (!std::isfinite(data.fov) || data.fov <= 0 || data.fov >= std::numbers::pi_v<float> || !std::isfinite(data.nearZ) ||
                !std::isfinite(data.farZ) || data.nearZ <= 0 || data.farZ <= data.nearZ) {
                return {};
            }
            const auto worldMatrix = detail::ActorWorldMatrix(*actor);
            if (!std::isfinite(worldMatrix.Determinant()) || std::abs(worldMatrix.Determinant()) < 0.000001f) {
                return {};
            }
            const float scale = 1.f / std::tan(data.fov * 0.5f);
            ViewDesc    view;
            view.scene          = scene;
            view.output         = output;
            view.view           = worldMatrix.Inverse();
            view.cameraPosition = {worldMatrix.v[12], worldMatrix.v[13], worldMatrix.v[14]};
            view.projection     = Matrix4{};
            std::ranges::fill(view.projection.v, 0.f);
            view.projection.v[0]  = scale * float(extent.height) / float(extent.width);
            view.projection.v[5]  = scale;
            view.projection.v[10] = data.farZ / (data.nearZ - data.farZ);
            view.projection.v[11] = -1;
            view.projection.v[14] = data.nearZ * data.farZ / (data.nearZ - data.farZ);
            return view;
        }
        return {};
    }

} // namespace sky::aurora
