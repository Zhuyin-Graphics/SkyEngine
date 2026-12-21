//
// Created by Zach Lee on 2021/11/12.
//

#pragma once

#include <core/event/Event.h>
#include <core/name/Name.h>
#include <core/template/ReferenceObject.h>
#include <core/util/Uuid.h>
#include <framework/world/Actor.h>

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace sky {

    class World;
    class TransformComponent;
    struct WorldDesc;
    struct WorldSignal;
    class WorldStreaming;
    using WorldPtr = CounterPtr<World>;

    // Domain-neutral declarative tick scheduling constraints resolved topologically per World.
    struct WorldSubSystemSchedule {
        // Optional logical group name that other subsystems may reference in runAfter/runBefore.
        Name              group;
        // Soft ordering constraints matching either a subsystem's registered Name or its group Name.
        std::vector<Name> runAfter;
        std::vector<Name> runBefore;
        // Deterministic tiebreaker among unconstrained peers (lower runs first).
        int32_t           order = 0;
    };

    class IWorldEvent {
    public:
        IWorldEvent()  = default;
        ~IWorldEvent() = default;

        using KeyType   = World *;
        using MutexType = void;

        virtual void OnActorAttached(Actor *actor) = 0;
        virtual void OnActorDetached(Actor *actor) = 0;
    };
    using WorldEvent = Event<IWorldEvent>;

    class IWorldSubSystem {
    public:
        IWorldSubSystem()          = default;
        virtual ~IWorldSubSystem() = default;

        virtual void OnAttachToWorld(World &world)
        {
        }
        virtual void OnDetachFromWorld(World &world)
        {
        }
        virtual void OnWorldReset(World &world)
        {
        }

        virtual void StartSimulation()
        {
        }
        virtual void StopSimulation()
        {
        }

        virtual WorldSubSystemSchedule GetTickSchedule() const
        {
            return {};
        }

        // Publishes committed inputs before actors; peers in this phase have no ordering guarantee.
        virtual void PreTick(float time)
        {
        }
        virtual void Tick(float time)
        {
        }
        virtual void PostTick(float time)
        {
        }
        virtual bool BeginAttachmentGroup(std::span<Actor *const> actors, std::string &error)
        {
            return true;
        }
        virtual void EndAttachmentGroup(bool commit)
        {
        }
        virtual void BeforeDetachGroup(std::span<Actor *const> actors)
        {
        }
        virtual bool CanDetachGroup(std::span<Actor *const> actors) const
        {
            return true;
        }
    };

    class World : public RefObject {
    public:
        ~World() override;

        static World *CreateWorld();

        World(const World &)            = delete;
        World &operator=(const World &) = delete;

        void Init();
        // Initializes subsystems once, then attaches loaded actors. Failure rolls back newly attached subsystems and actors.
        bool               Build(const WorldDesc &desc);
        const std::string &GetLastError() const
        {
            return lastError;
        }
        // The description the world was built from (may be null if built manually).
        const WorldDesc *GetWorldDesc() const;
        // Lazily-created, mutable description (for the editor to edit before Build).
        WorldDesc *GetMutableWorldDesc();
        void       Tick(float time);

        void SetPersistID(const Uuid &inID)
        {
            persistID = inID;
        }
        const Uuid &GetRuntimeId() const
        {
            return runtimeId;
        }

        const Uuid &GetPersistID() const
        {
            return persistID;
        }

        // Takes detached actors without hooks; Build attaches subsystems before actor components. Failure retains caller ownership.
        bool SetInitialActors(std::vector<std::unique_ptr<Actor>> &initialActors);

        Actor                                     *CreateActor(bool withTrans = true);
        Actor                                     *CreateActor(const char *name, bool withTrans = true);
        Actor                                     *CreateActor(const std::string &name, bool withTrans = true);
        Actor                                     *CreateActor(const Uuid &id, bool withTrans = true);
        Actor                                     *GetActorByUuid(const Uuid &id);
        const std::vector<std::unique_ptr<Actor>> &GetActors() const
        {
            return actors;
        }

        // Takes ownership; the actor must not already belong to a world.
        Actor *AttachToWorld(std::unique_ptr<Actor> actor);
        // Retains caller ownership on failure. Attachment hooks must not mutate world actor membership.
        Actor *TryAttachToWorld(std::unique_ptr<Actor> &actor);
        // Bounded host safe point: no Tick/query callbacks may mutate membership until publication.
        bool                  TryAttachGroup(std::vector<std::unique_ptr<Actor>> &group);
        bool                  CanDetachGroup(std::span<Actor *const> group) const;
        bool                  DetachGroup(std::span<Actor *const> group);
        WorldStreaming       &GetStreaming();
        const WorldStreaming *FindStreaming() const
        {
            return streaming.get();
        }
        // Releases ownership of the actor (returns it) so the caller can retain or move it.
        std::unique_ptr<Actor> DetachFromWorld(Actor *actor);
        void                   Reset();

        void             AddSubSystem(const Name &name, IWorldSubSystem *);
        IWorldSubSystem *GetSubSystem(const Name &name) const;
        std::vector<Name> GetSubSystemNames() const
        {
            std::vector<Name> names;
            names.reserve(subSystems.size());
            for (const auto &entry : subSystems) {
                names.push_back(entry.first);
            }
            return names;
        }

        // Dispatches a domain-neutral WorldSignal to listeners bound to this World.
        // Returns false when re-entrant depth reaches MAX_WORLD_SIGNAL_DEPTH.
        bool DispatchSignal(const WorldSignal &signal);

        // Iterates the attached subsystems and forwards to the matching
        // IWorldSubSystem hook (used to start/stop a runtime world).
        void StartSimulation();
        void StopSimulation();
        bool IsSimulating() const
        {
            return simulating;
        }

        // Defers transform matrix recomputation and ITransformEvent delivery until FlushDirtyTransforms()
        // or the outermost EndTransformBatch() / ScopedTransformBatch exit; const getters stay write-free.
        void     BeginTransformBatch() noexcept;
        void     EndTransformBatch();
        bool     IsTransformBatchActive() const noexcept
        {
            return transformBatchDepth > 0u;
        }
        bool     HasDirtyTransforms() const noexcept
        {
            return !dirtyTransforms.empty();
        }
        void     FlushDirtyTransforms();
        uint64_t GetTransformRecomputeCount() const noexcept
        {
            return transformRecomputeCount;
        }

    private:
        friend class Actor;
        friend class TransformComponent;
        friend class PreparedTransformUpdates;
        World() = default;
        void RegisterComponentTick(ComponentBase &component);
        void UnregisterComponentTick(ComponentBase &component);
        void EnqueueDirtyTransform(TransformComponent *component);
        void UnregisterDirtyTransform(TransformComponent *component) noexcept;
        void ClearDirtyTransformsForTeardown() noexcept;
        bool IsTearingDown() const noexcept
        {
            return tearingDown;
        }
        void RebuildSubSystemOrder();

        struct OrderedSubSystemEntry {
            Name             name;
            IWorldSubSystem *system = nullptr;
        };

        std::vector<std::unique_ptr<Actor>>                        actors;
        std::unordered_map<Uuid, size_t>                           actorIndex;
        std::unordered_map<Name, std::unique_ptr<IWorldSubSystem>> subSystems;
        std::vector<OrderedSubSystemEntry>                         orderedSubSystems;
        std::vector<ComponentBase *>                               tickComponents;
        std::vector<ComponentBase *>                               postTickComponents;
        std::vector<TransformComponent *>                          dirtyTransforms;

        Uuid persistID;
        Uuid runtimeId = Uuid::Create();

        std::unique_ptr<WorldDesc>      worldDesc;
        bool                            membershipLocked        = false;
        bool                            built                   = false;
        bool                            simulating              = false;
        bool                            tearingDown             = false;
        uint32_t                        signalDispatchDepth     = 0u;
        uint32_t                        transformBatchDepth     = 0u;
        uint64_t                        transformRecomputeCount = 0u;
        std::string                     lastError;
        std::unique_ptr<WorldStreaming> streaming;
    };

    class ScopedTransformBatch {
    public:
        explicit ScopedTransformBatch(World &inWorld) noexcept : world(inWorld)
        {
            world.BeginTransformBatch();
        }
        ~ScopedTransformBatch() noexcept
        {
            world.EndTransformBatch();
        }

        ScopedTransformBatch(const ScopedTransformBatch &)            = delete;
        ScopedTransformBatch &operator=(const ScopedTransformBatch &) = delete;
        ScopedTransformBatch(ScopedTransformBatch &&)                 = delete;
        ScopedTransformBatch &operator=(ScopedTransformBatch &&)      = delete;

    private:
        World &world;
    };
} // namespace sky
