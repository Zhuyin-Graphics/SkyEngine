//
// Created by Zach Lee on 2021/11/13.
//

#include <framework/world/World.h>

#include <framework/world/ComponentFactory.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/WorldDesc.h>
#include <framework/world/WorldSignal.h>
#include <framework/world/WorldStreaming.h>
#include <framework/world/WorldSubSystemRegistry.h>

#include <core/logger/Logger.h>
#include <core/profile/Profiler.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>

static const char *TAG = "World";

namespace sky {

    World::~World()
    {
        tearingDown = true;
        ClearDirtyTransformsForTeardown();
        streaming.reset();
        for (auto &actor : actors) {
            actor->DetachFromWorld();
        }
        actors.clear();
        actorIndex.clear();
        tickComponents.clear();
        postTickComponents.clear();
        dirtyTransforms.clear();
        simulating = false;

        for (auto it = orderedSubSystems.rbegin(); it != orderedSubSystems.rend(); ++it) {
            it->system->OnDetachFromWorld(*this);
        }
        orderedSubSystems.clear();
    }

    World *World::CreateWorld()
    {
        auto *world = new World();
        return world;
    }

    void World::Init()
    {
    }

    const WorldDesc *World::GetWorldDesc() const
    {
        return worldDesc.get();
    }

    WorldDesc *World::GetMutableWorldDesc()
    {
        if (worldDesc == nullptr) {
            worldDesc = std::make_unique<WorldDesc>();
        }
        return worldDesc.get();
    }

    bool World::SetInitialActors(std::vector<std::unique_ptr<Actor>> &initialActors)
    {
        lastError.clear();
        if (built || membershipLocked || !actors.empty() || streaming || !subSystems.empty()) {
            lastError = "Initial actors require a fresh world";
            return false;
        }
        std::unordered_map<Uuid, size_t> index;
        for (size_t i = 0; i < initialActors.size(); ++i) {
            const auto &actor = initialActors[i];
            if (!actor || actor->GetWorld() || !actor->GetUuid() || !index.emplace(actor->GetUuid(), i).second) {
                lastError = "Initial actors require unique valid UUIDs and detached ownership";
                return false;
            }
        }
        actors     = std::move(initialActors);
        actorIndex = std::move(index);
        return true;
    }

    bool World::Build(const WorldDesc &desc)
    {
        lastError.clear();
        const auto fail = [this](std::string reason) {
            lastError = std::move(reason);
            LOG_E(TAG, "%s", lastError.c_str());
            return false;
        };
        if (built) {
            return fail("World is already initialized; apply edited settings to a new runtime world");
        }
        struct PendingSystem {
            std::unique_ptr<IWorldSubSystem> system;
            Name                             name;
        };
        struct ResolvedEntry {
            const WorldSubSystemDesc     *entry = nullptr;
            WorldSubSystemRegistrationPtr registration;
        };
        std::vector<PendingSystem> pending;
        std::vector<ResolvedEntry> resolved;
        std::unordered_set<Name>   names;
        auto                      &registry = WorldSubSystemRegistry::Get();
        for (const auto &entry : desc.subSystems) {
            if (!names.insert(entry.name).second) {
                return fail("Duplicate world subsystem: " + std::string(entry.name.GetStr()));
            }
            if (!entry.enabled) {
                continue;
            }
            if (GetSubSystem(entry.name) != nullptr) {
                return fail("World subsystem is already attached: " + std::string(entry.name.GetStr()));
            }
            const auto registration = registry.GetRegistration(entry.name);
            if (registration == nullptr) {
                return fail("World subsystem is unavailable: " + std::string(entry.name.GetStr()));
            }
            if (registration->validate != nullptr) {
                std::string reason;
                if (!registration->validate(entry.config, reason)) {
                    return fail(std::string(entry.name.GetStr()) + ": " + reason);
                }
            }
            resolved.push_back({&entry, registration});
        }
        for (const auto &actor : actors) {
            for (const auto &[id, component] : actor->GetComponents()) {
                const auto *info = ComponentFactory::Get()->Find(id);
                if (!info) {
                    return fail("Component is not registered: " + id.ToString());
                }
                for (const auto &required : info->requiredSubSystems) {
                    const bool enabled = std::any_of(desc.subSystems.begin(), desc.subSystems.end(),
                                                     [&](const auto &entry) { return entry.name == required && entry.enabled; });
                    if (!enabled && !GetSubSystem(required)) {
                        return fail(info->name + " requires world subsystem " + std::string(required.GetStr()));
                    }
                }
            }
        }
        for (const auto &item : resolved) {
            auto                             factory   = item.registration->factory;
            std::unique_ptr<IWorldSubSystem> subSystem = factory(*this, item.entry->config);
            if (!subSystem) {
                return fail("World subsystem creation failed: " + std::string(item.entry->name.GetStr()));
            }
            pending.push_back({std::move(subSystem), item.entry->name});
        }
        if (&desc != worldDesc.get()) {
            worldDesc = std::make_unique<WorldDesc>(desc);
        }
        for (const auto &actor : actors) {
            actor->DetachFromWorld();
        }
        for (auto &entry : pending) {
            AddSubSystem(entry.name, entry.system.release());
        }
        for (const auto &actor : actors) {
            std::string error;
            if (!actor->AttachToWorld(this, &error)) {
                for (const auto &attached : actors)
                    attached->DetachFromWorld();
                for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
                    subSystems.at(it->name)->OnDetachFromWorld(*this);
                    subSystems.erase(it->name);
                }
                RebuildSubSystemOrder();
                return fail("Actor " + actor->GetName() + ": " + error);
            }
        }
        built = true;
        return true;
    }

    void World::Tick(float time)
    {
        if (streaming)
            streaming->Tick();
        FlushDirtyTransforms();
        for (const auto &entry : orderedSubSystems) {
            entry.system->PreTick(time);
        }
        FlushDirtyTransforms();
        {
            SKY_PROFILE_NAME("Actors Tick")
            for (auto *component : tickComponents) {
                component->Tick(time);
            }
        }
        FlushDirtyTransforms();

        {
            SKY_PROFILE_NAME("SubSystem Tick")
            for (const auto &entry : orderedSubSystems) {
                entry.system->Tick(time);
            }
        }
        FlushDirtyTransforms();
        {
            SKY_PROFILE_NAME("Actors PostTick")
            for (auto *component : postTickComponents) {
                component->PostTick(time);
            }
        }
        FlushDirtyTransforms();
        {
            SKY_PROFILE_NAME("SubSystem PostTick")
            for (const auto &entry : orderedSubSystems) {
                entry.system->PostTick(time);
            }
        }
        FlushDirtyTransforms();
    }

    Actor *World::CreateActor(const char *name, bool withTrans)
    {
        auto *actor = CreateActor(Uuid::Create(), withTrans);
        if (actor)
            actor->SetName(name);
        return actor;
    }

    Actor *World::CreateActor(const std::string &name, bool withTrans)
    {
        auto *actor = CreateActor(Uuid::Create(), withTrans);
        if (actor)
            actor->SetName(name);
        return actor;
    }

    Actor *World::CreateActor(bool withTrans)
    {
        return CreateActor("Actor", withTrans);
    }

    Actor *World::CreateActor(const Uuid &id, bool withTrans)
    {
        auto *actor = AttachToWorld(std::make_unique<Actor>(id));
        if (actor && withTrans) {
            actor->AddComponent<TransformComponent>();
        }
        return actor;
    }

    Actor *World::GetActorByUuid(const Uuid &id)
    {
        auto iter = actorIndex.find(id);
        return iter != actorIndex.end() ? actors[iter->second].get() : nullptr;
    }

    Actor *World::AttachToWorld(std::unique_ptr<Actor> actor)
    {
        return TryAttachToWorld(actor);
    }

    Actor *World::TryAttachToWorld(std::unique_ptr<Actor> &actor)
    {
        lastError.clear();
        if (membershipLocked || !actor || actor->GetWorld() || !actor->GetUuid() || actorIndex.contains(actor->GetUuid()) ||
            (streaming && streaming->OwnsActor(actor->GetUuid()))) {
            lastError = "Actor attachment requires a unique valid UUID and a detached actor";
            return nullptr;
        }
        Actor *ptr = actor.get();
        actors.emplace_back(std::move(actor));
        actorIndex[ptr->GetUuid()] = actors.size() - 1;
        if (!ptr->AttachToWorld(this, &lastError)) {
            actorIndex.erase(ptr->GetUuid());
            actor = std::move(actors.back());
            actors.pop_back();
            return nullptr;
        }
        WorldEvent::BroadCast(this, &IWorldEvent::OnActorAttached, ptr);
        return ptr;
    }

    std::unique_ptr<Actor> World::DetachFromWorld(Actor *actor)
    {
        if (membershipLocked || !actor || actor->GetWorld() != this)
            return {};
        auto iter = actorIndex.find(actor->GetUuid());
        if (iter == actorIndex.end()) {
            return nullptr;
        }

        WorldEvent::BroadCast(this, &IWorldEvent::OnActorDetached, actor);
        actor->DetachFromWorld();

        // Swap-remove: O(1) removal, keeping the dense actor list packed.
        const size_t index = iter->second;
        actorIndex.erase(iter);

        std::unique_ptr<Actor> owned = std::move(actors[index]);
        const size_t           last  = actors.size() - 1;
        if (index != last) {
            actors[index]                        = std::move(actors[last]);
            actorIndex[actors[index]->GetUuid()] = index;
        }
        actors.pop_back();
        return owned;
    }

    void World::Reset()
    {
        if (membershipLocked) {
            lastError = "Cannot reset during group publication";
            return;
        }
        tearingDown = true;
        ClearDirtyTransformsForTeardown();
        streaming.reset();
        simulating              = false;
        transformRecomputeCount = 0u;
        runtimeId               = Uuid::Create();
        for (auto &actor : actors) {
            actor->DetachFromWorld();
        }
        actors.clear();
        actorIndex.clear();
        tickComponents.clear();
        postTickComponents.clear();
        dirtyTransforms.clear();
        tearingDown = false;
        for (const auto &entry : orderedSubSystems) {
            entry.system->OnWorldReset(*this);
        }
    }

    void World::AddSubSystem(const Name &name, IWorldSubSystem *sys)
    {
        SKY_ASSERT(subSystems.emplace(name, sys).second);
        RebuildSubSystemOrder();
        sys->OnAttachToWorld(*this);
    }

    void World::RebuildSubSystemOrder()
    {
        orderedSubSystems.clear();
        struct ScheduleNode {
            Name                   name;
            IWorldSubSystem       *system = nullptr;
            WorldSubSystemSchedule schedule;
        };

        std::vector<ScheduleNode> nodes;
        nodes.reserve(subSystems.size());
        for (const auto &[name, sys] : subSystems) {
            if (sys) {
                nodes.push_back(ScheduleNode{name, sys.get(), sys->GetTickSchedule()});
            }
        }
        if (nodes.empty()) {
            return;
        }

        // Pre-sort by (order, name) so node indices define the exact deterministic tiebreaker.
        std::sort(nodes.begin(), nodes.end(), [](const ScheduleNode &a, const ScheduleNode &b) {
            if (a.schedule.order != b.schedule.order) {
                return a.schedule.order < b.schedule.order;
            }
            return a.name.GetStr() < b.name.GetStr();
        });

        const size_t                               n = nodes.size();
        std::unordered_map<Name, std::vector<size_t>> nameToIndices;
        nameToIndices.reserve(n * 2u);
        for (size_t i = 0; i < n; ++i) {
            nameToIndices[nodes[i].name].push_back(i);
            if (!nodes[i].schedule.group.Empty() && nodes[i].schedule.group != nodes[i].name) {
                nameToIndices[nodes[i].schedule.group].push_back(i);
            }
        }

        std::vector<std::vector<size_t>> adj(n);
        std::vector<uint32_t>            inDegree(n, 0u);
        const auto                       addEdge = [&](size_t from, size_t to) {
            if (from == to) {
                return;
            }
            auto &list = adj[from];
            if (std::find(list.begin(), list.end(), to) == list.end()) {
                list.push_back(to);
                ++inDegree[to];
            }
        };

        for (size_t i = 0; i < n; ++i) {
            for (const Name &dep : nodes[i].schedule.runAfter) {
                const auto it = nameToIndices.find(dep);
                if (it != nameToIndices.end()) {
                    for (const size_t u : it->second) {
                        addEdge(u, i);
                    }
                }
            }
            for (const Name &after : nodes[i].schedule.runBefore) {
                const auto it = nameToIndices.find(after);
                if (it != nameToIndices.end()) {
                    for (const size_t v : it->second) {
                        addEdge(i, v);
                    }
                }
            }
        }

        std::priority_queue<size_t, std::vector<size_t>, std::greater<size_t>> ready;
        for (size_t i = 0; i < n; ++i) {
            if (inDegree[i] == 0u) {
                ready.push(i);
            }
        }

        orderedSubSystems.reserve(n);
        while (!ready.empty()) {
            const size_t u = ready.top();
            ready.pop();
            orderedSubSystems.push_back({nodes[u].name, nodes[u].system});
            for (const size_t v : adj[u]) {
                if (--inDegree[v] == 0u) {
                    ready.push(v);
                }
            }
        }

        if (orderedSubSystems.size() < n) {
            LOG_W(TAG, "Cyclic WorldSubSystem tick schedule detected; breaking cycle deterministically");
            for (size_t i = 0; i < n; ++i) {
                if (inDegree[i] > 0u) {
                    orderedSubSystems.push_back({nodes[i].name, nodes[i].system});
                }
            }
        }
    }

    IWorldSubSystem *World::GetSubSystem(const Name &name) const
    {
        auto iter = subSystems.find(name);
        return iter != subSystems.end() ? iter->second.get() : nullptr;
    }

    WorldStreaming &World::GetStreaming()
    {
        if (!streaming)
            streaming = std::make_unique<WorldStreaming>(*this);
        return *streaming;
    }

    bool World::TryAttachGroup(std::vector<std::unique_ptr<Actor>> &group)
    {
        lastError.clear();
        if (membershipLocked) {
            lastError = "Attachment group is busy";
            return false;
        }
        std::unordered_set<Uuid> ids;
        std::vector<Actor *>     pointers;
        for (const auto &actor : group) {
            if (!actor || actor->GetWorld() || !actor->GetUuid() || actorIndex.contains(actor->GetUuid()) || !ids.insert(actor->GetUuid()).second) {
                lastError = "Attachment group requires unique detached actors";
                return false;
            }
            pointers.push_back(actor.get());
        }
        for (auto *actor : pointers) {
            for (const auto &[type, component] : actor->GetComponents()) {
                const auto *registration = ComponentFactory::Get()->Find(type);
                if (!registration) {
                    lastError = "Activation contains an unregistered component: " + type.ToString();
                    return false;
                }
                for (const auto &required : registration->requiredSubSystems) {
                    if (!GetSubSystem(required)) {
                        lastError = registration->name + " requires world subsystem " + std::string(required.GetStr());
                        return false;
                    }
                }
                if (component->PrepareForWorld(*this, lastError) != ComponentPreparation::Ready) {
                    if (lastError.empty())
                        lastError = "Attachment group is not ready";
                    return false;
                }
            }
        }
        membershipLocked = true;
        std::vector<IWorldSubSystem *> begun;
        for (const auto &[name, system] : subSystems) {
            if (!system->BeginAttachmentGroup(pointers, lastError)) {
                for (auto *previous : begun)
                    previous->EndAttachmentGroup(false);
                membershipLocked = false;
                return false;
            }
            begun.push_back(system.get());
        }
        const size_t start = actors.size();
        for (auto &actor : group) {
            actorIndex[actor->GetUuid()] = actors.size();
            actors.push_back(std::move(actor));
        }
        bool success = true;
        for (auto *actor : pointers) {
            if (!actor->AttachToWorld(this, &lastError, false)) {
                success = false;
                break;
            }
        }
        if (!success) {
            for (size_t i = 0; i < group.size(); ++i) {
                actors[start + i]->DetachFromWorld(false);
                actorIndex.erase(actors[start + i]->GetUuid());
                group[i] = std::move(actors[start + i]);
            }
            actors.resize(start);
        }
        for (auto *system : begun)
            system->EndAttachmentGroup(success);
        if (success) {
            group.clear();
            for (auto *actor : pointers) {
                ActorEvent::BroadCast(actor, &IActorEvent::OnAttachToWorld, this);
                WorldEvent::BroadCast(this, &IWorldEvent::OnActorAttached, actor);
            }
        }
        membershipLocked = false;
        return success;
    }

    bool World::CanDetachGroup(std::span<Actor *const> group) const
    {
        if (membershipLocked)
            return false;
        for (auto *actor : group) {
            if (!actor || actor->GetWorld() != this)
                return false;
            const auto found = actorIndex.find(actor->GetUuid());
            if (found == actorIndex.end() || actors[found->second].get() != actor)
                return false;
        }
        return std::all_of(subSystems.begin(), subSystems.end(), [&](const auto &entry) { return entry.second->CanDetachGroup(group); });
    }

    bool World::DetachGroup(std::span<Actor *const> group)
    {
        if (!CanDetachGroup(group))
            return false;
        std::unordered_set<Uuid> ids;
        for (auto *actor : group)
            if (!actor || actor->GetWorld() != this || !ids.insert(actor->GetUuid()).second)
                return false;
        membershipLocked = true;
        for (const auto &[name, system] : subSystems)
            system->BeforeDetachGroup(group);
        std::vector<std::unique_ptr<Actor>> retired;
        for (auto *actor : group) {
            WorldEvent::BroadCast(this, &IWorldEvent::OnActorDetached, actor);
            actor->DetachFromWorld();
            const auto index = actorIndex.at(actor->GetUuid());
            actorIndex.erase(actor->GetUuid());
            retired.push_back(std::move(actors[index]));
            if (index + 1 != actors.size()) {
                actors[index]                        = std::move(actors.back());
                actorIndex[actors[index]->GetUuid()] = index;
            }
            actors.pop_back();
        }
        retired.clear();
        membershipLocked = false;
        return true;
    }

    void World::RegisterComponentTick(ComponentBase &component)
    {
        const auto flags = component.GetTickFlags();
        if (HasTickFlag(flags, ComponentTickFlags::Tick)) {
            tickComponents.push_back(&component);
        }
        if (HasTickFlag(flags, ComponentTickFlags::PostTick)) {
            postTickComponents.push_back(&component);
        }
    }

    void World::UnregisterComponentTick(ComponentBase &component)
    {
        const auto flags = component.GetTickFlags();
        if (HasTickFlag(flags, ComponentTickFlags::Tick)) {
            std::erase(tickComponents, &component);
        }
        if (HasTickFlag(flags, ComponentTickFlags::PostTick)) {
            std::erase(postTickComponents, &component);
        }
    }

    void World::BeginTransformBatch() noexcept
    {
        ++transformBatchDepth;
    }

    void World::EndTransformBatch()
    {
        SKY_ASSERT(transformBatchDepth > 0u);
        if (transformBatchDepth == 0u) {
            return;
        }
        --transformBatchDepth;
        if (transformBatchDepth == 0u) {
            FlushDirtyTransforms();
        }
    }

    void World::EnqueueDirtyTransform(TransformComponent *component)
    {
        if (component == nullptr || tearingDown) {
            return;
        }
        if (component->inDirtyQueue) {
            if (component->dirtyWorld == this) {
                return;
            }
            if (component->dirtyWorld != nullptr) {
                component->dirtyWorld->UnregisterDirtyTransform(component);
            }
        }
        component->dirtyQueueIdx = dirtyTransforms.size();
        component->inDirtyQueue  = true;
        component->dirtyWorld    = this;
        dirtyTransforms.push_back(component);
    }

    void World::UnregisterDirtyTransform(TransformComponent *component) noexcept
    {
        if (component == nullptr || !component->inDirtyQueue || component->dirtyWorld != this) {
            return;
        }
        const size_t idx  = component->dirtyQueueIdx;
        const size_t last = dirtyTransforms.size() - 1u;
        SKY_ASSERT(idx < dirtyTransforms.size() && dirtyTransforms[idx] == component);
        if (idx < dirtyTransforms.size() && dirtyTransforms[idx] == component) {
            if (idx != last) {
                auto *moved          = dirtyTransforms[last];
                dirtyTransforms[idx] = moved;
                if (moved != nullptr) {
                    moved->dirtyQueueIdx = idx;
                }
            }
            dirtyTransforms.pop_back();
        }
        component->inDirtyQueue  = false;
        component->dirtyQueueIdx = 0u;
        component->dirtyWorld    = nullptr;
    }

    void World::ClearDirtyTransformsForTeardown() noexcept
    {
        for (auto *comp : dirtyTransforms) {
            if (comp != nullptr) {
                comp->inDirtyQueue  = false;
                comp->dirtyQueueIdx = 0u;
                comp->dirtyWorld    = nullptr;
                comp->worldDirty    = false;
                comp->notifyPending = false;
            }
        }
        dirtyTransforms.clear();
        transformBatchDepth = 0u;
    }

    void World::FlushDirtyTransforms()
    {
        if (dirtyTransforms.empty()) {
            return;
        }

        std::vector<TransformComponent *> queued;
        queued.swap(dirtyTransforms);
        for (auto *comp : queued) {
            if (comp != nullptr) {
                comp->inDirtyQueue  = false;
                comp->dirtyQueueIdx = 0u;
                comp->dirtyWorld    = nullptr;
            }
        }

        std::vector<TransformComponent::PendingNotification> notifications;
        notifications.reserve(queued.size());

        for (auto *comp : queued) {
            if (comp == nullptr) {
                continue;
            }
            if (comp->worldDirty) {
                auto *top = comp;
                while (top->parent != nullptr && top->parent->worldDirty) {
                    top = top->parent;
                }
                if (top->inDirtyQueue && top->dirtyWorld != nullptr) {
                    top->dirtyWorld->UnregisterDirtyTransform(top);
                }
                top->CollectSubtreeResolveAndNotify(notifications, /*forceResolve=*/false, /*forceNotify=*/false);
            } else if (comp->notifyPending) {
                comp->notifyPending = false;
                if (auto *actor = comp->GetActor(); actor != nullptr) {
                    TransformComponent::PendingNotification entry;
                    entry.world                = comp->GetAttachedWorld();
                    entry.detachedActor        = entry.world == nullptr ? actor : nullptr;
                    entry.actorId              = actor->GetUuid();
                    entry.actorIncarnation     = actor->GetIncarnation();
                    entry.componentIncarnation = comp->GetIncarnation();
                    entry.global               = comp->data.global;
                    entry.local                = comp->data.local;
                    notifications.push_back(entry);
                }
            }
        }

        TransformComponent::DispatchNotifications(notifications);

        // Return reserved capacity to dirtyTransforms when no re-entrant writes queued new entries.
        if (dirtyTransforms.empty()) {
            queued.clear();
            dirtyTransforms.swap(queued);
        }
    }

    bool World::DispatchSignal(const WorldSignal &signal)
    {
        if (signalDispatchDepth >= MAX_WORLD_SIGNAL_DEPTH) {
            LOG_W(TAG, "WorldSignal '%s' dropped: re-entrant depth limit %u reached", signal.name.GetStr().data(), MAX_WORLD_SIGNAL_DEPTH);
            return false;
        }
        WorldSignal copy = signal;
        copy.world       = this;
        copy.depth       = signalDispatchDepth;

        struct DepthGuard {
            uint32_t &depth;
            explicit DepthGuard(uint32_t &inDepth) noexcept : depth(inDepth)
            {
                ++depth;
            }
            ~DepthGuard() noexcept
            {
                --depth;
            }
        } guard(signalDispatchDepth);

        WorldSignalEvent::BroadCast(this, &IWorldSignalListener::OnWorldSignal, copy);
        return true;
    }

    void World::StartSimulation()
    {
        simulating = true;
        for (const auto &entry : orderedSubSystems) {
            entry.system->StartSimulation();
        }
    }

    void World::StopSimulation()
    {
        simulating = false;
        for (const auto &entry : orderedSubSystems) {
            entry.system->StopSimulation();
        }
    }
} // namespace sky
