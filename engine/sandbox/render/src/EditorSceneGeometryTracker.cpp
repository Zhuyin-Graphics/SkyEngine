#include <editor/render/EditorSceneGeometryTracker.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace sky::editor {
    namespace {
        SceneGeometryState ConvertState(aurora::SceneActorGeometryState state)
        {
            switch (state) {
            case aurora::SceneActorGeometryState::READY: return SceneGeometryState::READY;
            case aurora::SceneActorGeometryState::PENDING: return SceneGeometryState::PENDING;
            case aurora::SceneActorGeometryState::UNSUPPORTED: return SceneGeometryState::UNSUPPORTED;
            case aurora::SceneActorGeometryState::ERROR:
            default: return SceneGeometryState::ERROR;
            }
        }

        struct GeometryDiff {
            bool transform  = false;
            bool mesh       = false;
            bool capability = false;
            bool ready      = false;
            bool Any() const
            {
                return transform || mesh || capability || ready;
            }
            bool Semantic() const
            {
                return transform || mesh || capability;
            }
        };

        GeometryDiff DiffGeometryInstance(const SceneGeometryInstance &previous, SceneGeometryInstance &current)
        {
            GeometryDiff diff;
            diff.transform  = !std::equal(std::begin(current.world.v), std::end(current.world.v), std::begin(previous.world.v));
            diff.mesh       = current.mesh != previous.mesh || current.generation != previous.generation;
            diff.capability = current.material != previous.material || current.visibilityMask != previous.visibilityMask;
            if (previous.resources && current.resources) {
                diff.mesh |= previous.resources->parts.size() != current.resources->parts.size();
                diff.capability |= previous.resources->parts.size() != current.resources->parts.size();
                for (size_t j = 0; j < std::min(previous.resources->parts.size(), current.resources->parts.size()); ++j) {
                    const auto &x = previous.resources->parts[j], &y = current.resources->parts[j];
                    diff.mesh |= x.part != y.part || x.mesh.resource != y.mesh.resource;
                    diff.capability |= x.surface != y.surface || x.material.resource != y.material.resource;
                }
            }
            // Equal resource keys promise immutable bytes; a producer may return a fresh shared owner each extraction.
            if (!diff.mesh && !diff.capability && current.state == SceneGeometryState::READY && previous.state == SceneGeometryState::READY)
                current.resources = previous.resources;
            const bool bounds = current.bounds.has_value() != previous.bounds.has_value() ||
                                (current.bounds && previous.bounds &&
                                 (current.bounds->min != previous.bounds->min || current.bounds->max != previous.bounds->max));
            diff.ready = current.state != previous.state || current.resources != previous.resources || bounds || current.message != previous.message;
            current.transformRevision  = previous.transformRevision + uint64_t(diff.transform);
            current.geometryRevision   = previous.geometryRevision + uint64_t(diff.mesh);
            current.capabilityRevision = previous.capabilityRevision + uint64_t(diff.capability);
            current.readinessRevision  = previous.readinessRevision + uint64_t(diff.ready);
            return diff;
        }

        bool ValidBounds(const AABB &bounds)
        {
            for (uint32_t axis = 0; axis < 3; ++axis)
                if (!std::isfinite(bounds.min[axis]) || !std::isfinite(bounds.max[axis]) || bounds.min[axis] > bounds.max[axis])
                    return false;
            return true;
        }
    } // namespace

    EditorSceneGeometryTracker::~EditorSceneGeometryTracker()
    {
        ReleaseCpuGeometrySubscriptions();
    }

    void EditorSceneGeometryTracker::ReleaseCpuGeometrySubscriptions()
    {
        for (auto &mesh : subscribedMeshes) {
            if (mesh.IsValid()) {
                (void)mesh.UnsubscribeCpuGeometry();
            }
        }
        subscribedMeshes.clear();
    }

    void EditorSceneGeometryTracker::UpdateCpuGeometrySubscriptions()
    {
        std::vector<aurora::RenderMesh> desired;
        if (enabled && snapshot) {
            for (const auto &inst : snapshot->instances) {
                if (inst.state != SceneGeometryState::READY || !inst.resources) {
                    continue;
                }
                for (const auto &mesh : inst.resources->meshes) {
                    if (!mesh.IsValid()) {
                        continue;
                    }
                    if (std::ranges::none_of(desired, [&](const auto &existing) { return existing.GetHandle() == mesh.GetHandle(); })) {
                        desired.push_back(mesh);
                    }
                }
            }
        }
        for (auto &mesh : desired) {
            if (std::ranges::none_of(subscribedMeshes, [&](const auto &existing) { return existing.GetHandle() == mesh.GetHandle(); })) {
                (void)mesh.SubscribeCpuGeometry();
            }
        }
        for (auto &oldMesh : subscribedMeshes) {
            if (oldMesh.IsValid() &&
                std::ranges::none_of(desired, [&](const auto &kept) { return kept.GetHandle() == oldMesh.GetHandle(); })) {
                (void)oldMesh.UnsubscribeCpuGeometry();
            }
        }
        subscribedMeshes = std::move(desired);
    }

    void EditorSceneGeometryTracker::SetEnabled(aurora::RenderSceneBridge *bridge, bool value)
    {
        enabled = value;
        ReleaseCpuGeometrySubscriptions();
        snapshot.reset();
        snapshotIndex.clear();
        pendingFull.reset();
        pendingUpdated.clear();
        pendingRemoved.clear();
        pendingForceRebuild = false;
        if (bridge) {
            bridge->SetObserver(enabled ? this : nullptr);
        }
    }

    void EditorSceneGeometryTracker::Reset()
    {
        ReleaseCpuGeometrySubscriptions();
        snapshot.reset();
        snapshotIndex.clear();
        instanceGenerations.clear();
        pendingFull.reset();
        pendingUpdated.clear();
        pendingRemoved.clear();
        pendingForceRebuild = false;
        ++geometryRevision;
    }

    std::shared_ptr<const SceneGeometrySnapshot> EditorSceneGeometryTracker::Snapshot() const
    {
        return snapshot;
    }

    std::vector<aurora::RenderEntityRef>
    EditorSceneGeometryTracker::HighlightEntities(const aurora::RenderSceneBridge &bridge, std::span<const Uuid> actors) const
    {
        std::vector<aurora::RenderEntityRef> result;
        if (!snapshot) {
            return result;
        }
        for (const auto &actor : actors) {
            const auto found = snapshotIndex.find(actor);
            if (found == snapshotIndex.end())
                continue;
            const auto &geometry = snapshot->instances[found->second];
            if (geometry.state != SceneGeometryState::READY || !geometry.resources)
                continue;
            for (const auto &entry : bridge.LiveEntities(std::span{&actor, 1})) {
                if (entry.component != geometry.component)
                    continue;
                const auto part = std::ranges::find_if(geometry.resources->parts, [&](const auto &candidate) {
                    return candidate.part == entry.part && SupportsSceneHighlight(*geometry.resources, candidate);
                });
                if (part == geometry.resources->parts.end())
                    continue;
                if (std::ranges::find(result, entry.id) == result.end())
                    result.push_back(entry.id);
            }
        }
        return result;
    }

    std::optional<AABB> EditorSceneGeometryTracker::SubjectBounds() const
    {
        std::optional<AABB> result;
        if (!snapshot)
            return result;
        for (const auto &instance : snapshot->instances) {
            if (!instance.bounds)
                return {};
            const auto bounds = AABB::Transform(*instance.bounds, instance.world);
            if (!ValidBounds(bounds))
                return {};
            if (result)
                result->Merge(bounds);
            else
                result = bounds;
        }
        return result;
    }

    SceneGeometryInstance EditorSceneGeometryTracker::MakeInstance(aurora::SceneActorGeometryRecord record)
    {
        SceneGeometryInstance instance;
        instance.actor          = record.actor;
        instance.component      = record.component;
        instance.mesh           = record.mesh;
        instance.material       = record.material;
        instance.world          = record.world;
        instance.visibilityMask = record.visibilityMask;
        instance.state          = ConvertState(record.state);
        instance.bounds         = record.bounds;
        instance.resources      = std::move(record.resources);
        instance.message        = std::move(record.message);
        instance.selectable     = record.selectable;
        instance.occluder       = record.occluder;
        auto identity           = instanceGenerations.find(instance.actor);
        if (identity == instanceGenerations.end())
            identity = instanceGenerations.emplace(instance.actor, ++nextInstanceGeneration).first;
        instance.generation = identity->second;
        return instance;
    }

    void EditorSceneGeometryTracker::OnWorldBound(World *)
    {
        Reset();
    }

    void EditorSceneGeometryTracker::OnWorldStructureChanged()
    {
        ++geometryRevision;
    }

    void EditorSceneGeometryTracker::OnFullSyncBegin(uint64_t sourceRevision)
    {
        pendingSourceRevision = sourceRevision;
        pendingFull           = std::make_shared<SceneGeometrySnapshot>();
    }

    void EditorSceneGeometryTracker::OnFullSyncRecord(aurora::SceneActorGeometryRecord record)
    {
        if (pendingFull) {
            pendingFull->instances.push_back(MakeInstance(std::move(record)));
        }
    }

    void EditorSceneGeometryTracker::OnFullSyncEnd()
    {
        auto geometry = std::move(pendingFull);
        if (!geometry) {
            return;
        }
        bool                     semanticChanged = !snapshot || pendingSourceRevision != resourceRevision;
        std::map<Uuid, uint32_t> nextIndex;
        for (uint32_t i = 0; i < geometry->instances.size(); ++i) {
            auto &current = geometry->instances[i];
            nextIndex.emplace(current.actor, i);
            const auto found = snapshotIndex.find(current.actor);
            if (!snapshot || found == snapshotIndex.end()) {
                geometry->changed.push_back(i);
                semanticChanged = true;
                continue;
            }
            const auto diff = DiffGeometryInstance(snapshot->instances[found->second], current);
            if (diff.Any())
                geometry->changed.push_back(i);
            semanticChanged |= diff.Semantic();
        }
        for (const auto &[actor, index] : snapshotIndex) {
            if (!nextIndex.contains(actor)) {
                geometry->removed.push_back(actor);
                semanticChanged = true;
            }
        }
        if (semanticChanged)
            ++geometryRevision;
        resourceRevision   = pendingSourceRevision;
        geometry->revision = geometryRevision;
        if (!snapshot || semanticChanged || !geometry->changed.empty() || !geometry->removed.empty() || snapshot->revision != geometryRevision) {
            geometry->baseVersion = snapshot ? snapshot->version : 0;
            geometry->version     = ++snapshotVersion;
            snapshot              = std::move(geometry);
            snapshotIndex         = std::move(nextIndex);
            UpdateCpuGeometrySubscriptions();
        }
    }

    void EditorSceneGeometryTracker::OnIncrementalSyncBegin(uint64_t sourceRevision)
    {
        pendingSourceRevision = sourceRevision;
        pendingUpdated.clear();
        pendingRemoved.clear();
        pendingForceRebuild = !snapshot;
    }

    void EditorSceneGeometryTracker::OnIncrementalActorRecords(const Uuid &actor, std::span<aurora::SceneActorGeometryRecord> records)
    {
        if (records.size() > 1u) {
            pendingForceRebuild = true;
        } else if (records.size() == 1u) {
            pendingUpdated.emplace(actor, MakeInstance(std::move(records.front())));
        } else {
            pendingUpdated.emplace(actor, std::nullopt);
        }
    }

    void EditorSceneGeometryTracker::OnIncrementalActorRemoved(const Uuid &actor)
    {
        instanceGenerations.erase(actor);
        pendingRemoved.push_back(actor);
    }

    bool EditorSceneGeometryTracker::OnIncrementalSyncEnd()
    {
        if (!snapshot || pendingForceRebuild) {
            pendingUpdated.clear();
            pendingRemoved.clear();
            pendingForceRebuild = false;
            return true;
        }

        std::vector<Uuid>                                        removals;
        std::vector<SceneGeometryInstance>                       additions;
        std::vector<std::pair<uint32_t, SceneGeometryInstance>>  modifications;
        bool                                                     semanticChanged = false;

        for (const auto &actorId : pendingRemoved) {
            if (snapshotIndex.contains(actorId)) {
                removals.push_back(actorId);
                semanticChanged = true;
            }
        }
        for (auto &[actorId, maybeInst] : pendingUpdated) {
            const auto found = snapshotIndex.find(actorId);
            if (!maybeInst) {
                if (found != snapshotIndex.end()) {
                    removals.push_back(actorId);
                    semanticChanged = true;
                }
                continue;
            }
            if (found == snapshotIndex.end()) {
                additions.push_back(std::move(*maybeInst));
                semanticChanged = true;
            } else {
                auto      &current = *maybeInst;
                const auto diff    = DiffGeometryInstance(snapshot->instances[found->second], current);
                if (diff.Any()) {
                    modifications.emplace_back(found->second, std::move(current));
                    semanticChanged |= diff.Semantic();
                }
            }
        }
        if (semanticChanged) {
            ++geometryRevision;
        }
        resourceRevision = pendingSourceRevision;
        if (semanticChanged || !removals.empty() || !additions.empty() || !modifications.empty() || snapshot->revision != geometryRevision) {
            auto nextSnapshot         = std::make_shared<SceneGeometrySnapshot>();
            nextSnapshot->instances   = snapshot->instances;
            nextSnapshot->revision    = geometryRevision;
            nextSnapshot->baseVersion = snapshot->version;
            nextSnapshot->version     = ++snapshotVersion;
            std::vector<Uuid> changedActors;
            changedActors.reserve(modifications.size() + additions.size());
            for (auto &[idx, inst] : modifications) {
                changedActors.push_back(inst.actor);
                nextSnapshot->instances[idx] = std::move(inst);
            }
            for (const auto &actorId : removals) {
                const auto it = snapshotIndex.find(actorId);
                if (it == snapshotIndex.end()) {
                    continue;
                }
                const uint32_t idx     = it->second;
                const uint32_t lastIdx = static_cast<uint32_t>(nextSnapshot->instances.size() - 1);
                if (idx != lastIdx) {
                    const Uuid movedActor        = nextSnapshot->instances[lastIdx].actor;
                    nextSnapshot->instances[idx] = std::move(nextSnapshot->instances[lastIdx]);
                    snapshotIndex[movedActor]    = idx;
                }
                nextSnapshot->instances.pop_back();
                snapshotIndex.erase(it);
                nextSnapshot->removed.push_back(actorId);
            }
            for (auto &inst : additions) {
                const uint32_t idx = static_cast<uint32_t>(nextSnapshot->instances.size());
                changedActors.push_back(inst.actor);
                snapshotIndex.emplace(inst.actor, idx);
                nextSnapshot->instances.push_back(std::move(inst));
            }
            for (const auto &actorId : changedActors) {
                if (const auto it = snapshotIndex.find(actorId); it != snapshotIndex.end()) {
                    nextSnapshot->changed.push_back(it->second);
                }
            }
            snapshot = std::move(nextSnapshot);
            UpdateCpuGeometrySubscriptions();
        }
        pendingUpdated.clear();
        pendingRemoved.clear();
        return false;
    }

} // namespace sky::editor
