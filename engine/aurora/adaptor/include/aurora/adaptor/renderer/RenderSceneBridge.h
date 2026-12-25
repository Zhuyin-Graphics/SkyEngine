#pragma once

#include <aurora/adaptor/renderer/ISceneRenderExtensionSource.h>
#include <aurora/renderer/SceneEntityIdAllocator.h>
#include <memory>
#include <span>

namespace sky {
    class Actor;
    class World;
} // namespace sky

namespace sky::aurora {
    enum class SceneActorGeometryState : uint8_t { READY, PENDING, UNSUPPORTED, ERROR, END };
    struct SceneActorGeometryRecord {
        Uuid                                      actor;
        Uuid                                      component;
        Uuid                                      mesh;
        Uuid                                      material;
        Matrix4                                   world          = RenderIdentityMatrix();
        uint64_t                                  visibilityMask = ~uint64_t{0};
        SceneActorGeometryState                   state          = SceneActorGeometryState::PENDING;
        std::optional<AABB>                       bounds;
        std::shared_ptr<const SceneMeshResources> resources;
        std::string                               message;
        bool                                      selectable = true;
        bool                                      occluder   = true;
    };

    // Optional read-only geometry sync observer (e.g., editor picking/highlight tracking). Zero cost when null.
    class ISceneBridgeObserver {
    public:
        virtual ~ISceneBridgeObserver()                                                                        = default;
        virtual void OnWorldBound(World *world)                                                                = 0;
        virtual void OnWorldStructureChanged()                                                                 = 0;
        virtual void OnFullSyncBegin(uint64_t sourceRevision)                                                  = 0;
        virtual void OnFullSyncRecord(SceneActorGeometryRecord record)                                         = 0;
        virtual void OnFullSyncEnd()                                                                           = 0;
        virtual void OnIncrementalSyncBegin(uint64_t sourceRevision)                                           = 0;
        virtual void OnIncrementalActorRecords(const Uuid &actor, std::span<SceneActorGeometryRecord> records) = 0;
        virtual void OnIncrementalActorRemoved(const Uuid &actor)                                              = 0;
        // Returns true if the observer requires a full resync on the next Append.
        virtual bool OnIncrementalSyncEnd()                                                                    = 0;
    };

    class RenderSceneBridge {
    public:
        struct LiveEntityEntry {
            RenderEntityRef id;
            Uuid            component;
            uint32_t        part = 0;
        };

        RenderSceneBridge(RendererInfo                            info,
                          std::shared_ptr<ISceneResourceSource>   resources,
                          std::shared_ptr<SceneEntityIdAllocator> entityIds = {});
        ~RenderSceneBridge();
        RenderSceneBridge(const RenderSceneBridge &)            = delete;
        RenderSceneBridge &operator=(const RenderSceneBridge &) = delete;

        void SetWorld(World *world);
        void SetObserver(ISceneBridgeObserver *observer);
        // Resolve live bridge identities for the requested actors.
        std::vector<RenderEntityRef> Entities(std::span<const Uuid> actors) const;
        std::vector<LiveEntityEntry> LiveEntities(std::span<const Uuid> actors) const;
        // The sole host seals/submits this packet after World::Tick; BUSY retains that same packet.
        std::optional<RendererError>      Append(FramePacket &packet, SceneId scene, ViewportId output = {});
        std::optional<ViewDesc>           Camera(SceneId scene, ViewportId output, Extent2D extent) const;
        void                              OnEvent(const RendererEvent &event);
        const std::vector<RendererError> &GetIssues() const;
        // Number of actors evaluated during the most recent Append (0 on steady-state incremental frames).
        uint64_t LastAppendEvaluatedActorCount() const;

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };
} // namespace sky::aurora
