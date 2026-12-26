#pragma once

#include <aurora/adaptor/renderer/RenderSceneBridge.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sky::editor {

    enum class SceneGeometryState : uint8_t { READY, PENDING, UNSUPPORTED, ERROR, END };

    struct SceneGeometryInstance {
        Uuid                                              actor, mesh, material;
        Matrix4                                           world;
        uint64_t                                          visibilityMask = ~uint64_t{0};
        SceneGeometryState                                state          = SceneGeometryState::PENDING;
        std::optional<AABB>                               bounds;
        std::shared_ptr<const aurora::SceneMeshResources> resources;
        std::string                                       message;
        Uuid                                              component;
        uint64_t generation = 1, transformRevision = 1, geometryRevision = 1, capabilityRevision = 1, readinessRevision = 1;
        bool     selectable = true, occluder = true;
    };

    struct SceneGeometrySnapshot {
        uint64_t                           revision = 0;
        std::vector<SceneGeometryInstance> instances;
        // Version zero is a full external snapshot; deltas address this exact owned instances vector.
        uint64_t              version = 0, baseVersion = 0;
        std::vector<uint32_t> changed;
        std::vector<Uuid>     removed;
    };

    inline bool SupportsSceneHighlight(const aurora::SceneMeshResources &resources, const aurora::SceneResourcePart &part)
    {
        if (!part.surface.SupportsGeometry() || resources.meshes.empty())
            return false;
        const uint32_t subCount = std::max<uint32_t>(1u, resources.lod0SubMeshCount);
        return part.meshHandle.IsValid() && part.part < subCount;
    }

    // Editor-owned observer maintaining incremental CPU picking/highlight snapshots from RenderSceneBridge.
    class EditorSceneGeometryTracker final : public aurora::ISceneBridgeObserver {
    public:
        EditorSceneGeometryTracker() = default;
        ~EditorSceneGeometryTracker() override;

        void SetEnabled(aurora::RenderSceneBridge *bridge, bool enabled);
        void Reset();

        std::shared_ptr<const SceneGeometrySnapshot> Snapshot() const;
        std::vector<aurora::RenderEntityRef>         HighlightEntities(const aurora::RenderSceneBridge &bridge, std::span<const Uuid> actors) const;
        std::optional<AABB>                          SubjectBounds() const;

        void OnWorldBound(World *world) override;
        void OnWorldStructureChanged() override;
        void OnFullSyncBegin(uint64_t sourceRevision) override;
        void OnFullSyncRecord(aurora::SceneActorGeometryRecord record) override;
        void OnFullSyncEnd() override;
        void OnIncrementalSyncBegin(uint64_t sourceRevision) override;
        void OnIncrementalActorRecords(const Uuid &actor, std::span<aurora::SceneActorGeometryRecord> records) override;
        void OnIncrementalActorRemoved(const Uuid &actor) override;
        bool OnIncrementalSyncEnd() override;

    private:
        SceneGeometryInstance MakeInstance(aurora::SceneActorGeometryRecord record);
        void                  UpdateCpuGeometrySubscriptions();
        void                  ReleaseCpuGeometrySubscriptions();

        bool                                         enabled                = false;
        uint64_t                                     geometryRevision       = 0;
        uint64_t                                     resourceRevision       = 0;
        uint64_t                                     snapshotVersion        = 0;
        uint64_t                                     nextInstanceGeneration = 0;
        std::shared_ptr<const SceneGeometrySnapshot> snapshot;
        std::map<Uuid, uint32_t>                     snapshotIndex;
        std::map<Uuid, uint64_t>                     instanceGenerations;
        std::vector<aurora::RenderMesh>              subscribedMeshes;

        // Per-sync transient state populated between Begin/End callbacks.
        uint64_t                                             pendingSourceRevision = 0;
        std::shared_ptr<SceneGeometrySnapshot>               pendingFull;
        std::map<Uuid, std::optional<SceneGeometryInstance>> pendingUpdated;
        std::vector<Uuid>                                    pendingRemoved;
        bool                                                 pendingForceRebuild = false;
    };

} // namespace sky::editor
