//
// Created on 2026/12/25.
//

#include <terrain/adaptor/TerrainRenderSource.h>

#include <aurora/renderer/SceneExtensionRetirementQueue.h>

#include <algorithm>
#include <utility>

namespace sky::terrain {
    namespace {
        constexpr uint32_t kMaxPacketTilesPerSync = 64u;
        constexpr size_t   kMaxPacketBytesPerSync = 4u * 1024u * 1024u;
        constexpr size_t   kSnapshotOverheadBytes = sizeof(TerrainMeta) + sizeof(TerrainMaterialConfig) + 64u;
        constexpr size_t   kTileOverheadBytes     = 32u;
    } // namespace

    void TerrainRenderSource::Submit(std::shared_ptr<const TerrainRenderSnapshot> snapshot)
    {
        if (!snapshot || !snapshot->worldId) {
            return;
        }
        auto &track          = worlds[snapshot->worldId];
        if (track.pendingRemoveWorld) {
            track.pendingRemoveWorld = false;
            track.needsFullSync      = true;
        }
        track.meta           = snapshot->meta;
        track.material       = snapshot->material;
        track.latestRevision = std::max(track.latestRevision + 1u, snapshot->revision);

        if (snapshot->resetAll) {
            track.resident.clear();
            track.pendingAdded.clear();
            track.pendingRemoved.clear();
            track.needsFullSync = true;
        }
        for (const auto &rem : snapshot->removed) {
            const TileLodKey key{rem.coord, rem.lod};
            track.resident.erase(key);
            if (!track.needsFullSync) {
                track.pendingRemoved.push_back(rem);
            }
        }
        for (const auto &tile : snapshot->addedOrUpdated) {
            const TileLodKey key{tile.coord, tile.lod};
            track.resident[key] = tile;
            if (!track.needsFullSync) {
                track.pendingAdded.push_back(key);
            }
        }
    }

    void TerrainRenderSource::RemoveWorld(const Uuid &worldId)
    {
        const auto it = worlds.find(worldId);
        if (it == worlds.end()) {
            std::erase_if(boundViewports, [&](const auto &entry) { return entry.second == worldId; });
            return;
        }
        const bool hasBoundViewport =
            std::any_of(boundViewports.begin(), boundViewports.end(), [&](const auto &entry) { return entry.second == worldId; });
        if (it->second.emittedRevision == 0u && !hasBoundViewport) {
            worlds.erase(it);
            return;
        }
        auto &track              = it->second;
        track.pendingRemoveWorld = true;
        track.resident.clear();
        track.pendingAdded.clear();
        track.pendingRemoved.clear();
        track.needsFullSync = true;
        ++track.latestRevision;
    }

    void TerrainRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid()) {
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        }
        registeredScene = {};
        hostEpoch       = 0u;
        boundViewports.clear();
        std::erase_if(worlds, [](const auto &entry) { return entry.second.pendingRemoveWorld; });
    }

    bool TerrainRenderSource::HasPendingSync() const
    {
        for (const auto &[worldId, track] : worlds) {
            if (track.pendingRemoveWorld) {
                return true;
            }
            if (track.resident.empty() && track.pendingRemoved.empty() && !(track.needsFullSync && track.emittedRevision > 0u)) {
                continue;
            }
            if (track.needsFullSync || !track.pendingAdded.empty() || !track.pendingRemoved.empty() || track.sentRevision < track.latestRevision) {
                return true;
            }
        }
        return false;
    }

    std::optional<aurora::RendererError>
    TerrainRenderSource::Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Terrain source requires an active renderer"};
        }
        if (context.shaders.mode == aurora::ShaderResourceMode::DEVELOPMENT && !context.shaders.sources) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Terrain host shader resources are unavailable"};
        }

        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch;
        auto       candidate  = newSession ? std::make_shared<TerrainRenderFeature>(context.shaders) : feature;

        std::vector<aurora::FrameExtensionPayload> additions;
        std::vector<Uuid>                          worldsToErase;
        for (const auto &[worldId, track] : worlds) {
            if (!track.pendingRemoveWorld) {
                continue;
            }
            if (newSession) {
                worldsToErase.push_back(worldId);
                continue;
            }
            aurora::ViewportId targetOutput{};
            for (const auto &view : context.views) {
                if (view.world == worldId && view.output.IsValid()) {
                    targetOutput = view.output;
                    break;
                }
            }
            if (!targetOutput.IsValid()) {
                for (const auto &[vpKey, boundWorld] : boundViewports) {
                    if (boundWorld == worldId) {
                        const aurora::ViewportId candidateOut{vpKey.first, vpKey.second};
                        if (candidateOut.IsValid()) {
                            targetOutput = candidateOut;
                            break;
                        }
                    }
                }
            }
            if (!targetOutput.IsValid()) {
                for (const auto &view : context.views) {
                    if (view.output.IsValid()) {
                        targetOutput = view.output;
                        break;
                    }
                }
            }
            if (!targetOutput.IsValid()) {
                continue;
            }
            TerrainRenderSnapshot clearSnap;
            clearSnap.worldId  = worldId;
            clearSnap.meta     = track.meta;
            clearSnap.material = track.material;
            clearSnap.resetAll = true;
            clearSnap.revision = track.emittedRevision + 1u;
            auto encoded       = EncodeTerrainRenderSnapshot(std::move(clearSnap), targetOutput);
            if (const auto *err = std::get_if<aurora::RendererError>(&encoded)) {
                return *err;
            }
            additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
            worldsToErase.push_back(worldId);
        }

        struct WorldCommitState {
            bool                    replacePendingAdded = false;
            std::vector<TileLodKey> nextPendingAdded;
            bool                    clearFullSync       = false;
            size_t                  addedConsumed       = 0u;
            bool                    clearRemoved        = false;
            bool                    advanceRev          = false;
        };
        std::unordered_map<Uuid, WorldCommitState> commitStates;
        std::vector<std::pair<ViewportKey, Uuid>>  pendingBindings;

        for (const auto &view : context.views) {
            if (!view.world || !view.output.IsValid()) {
                continue;
            }
            const auto it = worlds.find(view.world);
            if (it == worlds.end() || it->second.pendingRemoveWorld ||
                (it->second.resident.empty() && it->second.pendingRemoved.empty() && !(it->second.needsFullSync && it->second.emittedRevision > 0u))) {
                continue;
            }
            const auto &track = it->second;

            const bool        firstViewForWorld = !commitStates.contains(view.world);
            const ViewportKey vpKey{view.output.index, view.output.generation};
            const auto        vpIt            = boundViewports.find(vpKey);
            const bool        isCurrentlyBound = !newSession && vpIt != boundViewports.end() && vpIt->second == view.world;
            const bool        viewportUnbound  = !isCurrentlyBound && !track.resident.empty();

            const bool needsFull = firstViewForWorld && (newSession || track.needsFullSync);
            const bool hasDelta  = firstViewForWorld &&
                                   (track.sentRevision < track.latestRevision || !track.pendingAdded.empty() || !track.pendingRemoved.empty());
            if (!needsFull && !hasDelta && !viewportUnbound) {
                continue;
            }

            TerrainRenderSnapshot delta;
            delta.worldId  = view.world;
            delta.meta     = track.meta;
            delta.material = track.material;

            auto          &commit     = commitStates[view.world];
            const uint32_t tileBudget = std::clamp(
                track.material.maxUploadsPerFrame > 0u ? track.material.maxUploadsPerFrame : kMaxPacketTilesPerSync, 1u, 256u);

            if (needsFull) {
                // Stage pendingAdded coarsest LOD first without mutating track until all encodings succeed.
                commit.nextPendingAdded.clear();
                commit.nextPendingAdded.reserve(track.resident.size());
                for (const auto &[key, data] : track.resident) {
                    commit.nextPendingAdded.push_back(key);
                }
                std::stable_sort(commit.nextPendingAdded.begin(), commit.nextPendingAdded.end(),
                                 [](const TileLodKey &a, const TileLodKey &b) { return a.lod > b.lod; });
                commit.replacePendingAdded = true;
                commit.clearRemoved        = true;
                commit.clearFullSync       = true;
                commit.advanceRev          = true;

                delta.resetAll        = true;
                size_t estimatedBytes = kSnapshotOverheadBytes;
                for (const auto &key : commit.nextPendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t tileBytes =
                        kTileOverheadBytes + found->second.heights.size() * sizeof(float) + found->second.splatRgba.size();
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= tileBudget || estimatedBytes + tileBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += tileBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else if (hasDelta) {
                delta.resetAll      = false;
                delta.removed       = track.pendingRemoved;
                commit.clearRemoved = true;
                commit.advanceRev   = true;
                const std::vector<TileLodKey> *addedSource = &track.pendingAdded;
                if (track.pendingAdded.size() > tileBudget) {
                    commit.nextPendingAdded = track.pendingAdded;
                    std::stable_sort(commit.nextPendingAdded.begin(), commit.nextPendingAdded.end(),
                                     [](const TileLodKey &a, const TileLodKey &b) { return a.lod > b.lod; });
                    commit.replacePendingAdded = true;
                    addedSource                = &commit.nextPendingAdded;
                }
                size_t estimatedBytes = kSnapshotOverheadBytes + delta.removed.size() * sizeof(TerrainTileLodRef);
                for (const auto &key : *addedSource) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t tileBytes =
                        kTileOverheadBytes + found->second.heights.size() * sizeof(float) + found->second.splatRgba.size();
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= tileBudget || estimatedBytes + tileBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += tileBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else {
                // One-time viewport bind for a second/new viewport observing an already-synced world.
                delta.revision = track.emittedRevision + (commit.advanceRev ? 1u : 0u);
                delta.resetAll = false;
            }

            auto encoded = EncodeTerrainRenderSnapshot(std::move(delta), view.output);
            if (const auto *err = std::get_if<aurora::RendererError>(&encoded)) {
                return *err;
            }
            additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
            if (!track.resident.empty()) {
                pendingBindings.emplace_back(vpKey, view.world);
            }
        }

        std::vector<ViewportKey> pendingUnbinds;
        if (!newSession) {
            for (const auto &[vpKey, prevWorld] : boundViewports) {
                if (std::find(worldsToErase.begin(), worldsToErase.end(), prevWorld) != worldsToErase.end()) {
                    continue;
                }
                if (commitStates.contains(prevWorld)) {
                    const auto wIt = worlds.find(prevWorld);
                    if (wIt != worlds.end() && wIt->second.resident.empty()) {
                        continue;
                    }
                }
                const bool rebound = std::any_of(pendingBindings.begin(), pendingBindings.end(),
                                                 [&](const auto &binding) { return binding.first == vpKey; });
                if (rebound) {
                    continue;
                }
                bool stillBound = false;
                for (const auto &view : context.views) {
                    if (!view.output.IsValid() || view.world != prevWorld) {
                        continue;
                    }
                    const ViewportKey viewVp{view.output.index, view.output.generation};
                    if (viewVp == vpKey) {
                        const auto wIt = worlds.find(prevWorld);
                        if (wIt != worlds.end() && !wIt->second.pendingRemoveWorld && !wIt->second.resident.empty()) {
                            stillBound = true;
                            break;
                        }
                    }
                }
                if (!stillBound) {
                    const aurora::ViewportId targetOutput{vpKey.first, vpKey.second};
                    if (targetOutput.IsValid()) {
                        auto encoded = EncodeTerrainViewportUnbind(targetOutput);
                        if (const auto *err = std::get_if<aurora::RendererError>(&encoded)) {
                            return *err;
                        }
                        additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
                    }
                    pendingUnbinds.push_back(vpKey);
                }
            }
        }

        if (newSession) {
            boundViewports.clear();
        }
        if (newSession && !additions.empty()) {
            packet.featureCommands.push_back(aurora::RegisterSceneExtension{id, context.scene, candidate});
            feature         = std::move(candidate);
            shaders         = context.shaders;
            registeredScene = context.scene;
            hostEpoch       = context.hostEpoch;
        }
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.begin()), std::make_move_iterator(additions.end()));

        for (const auto &vpKey : pendingUnbinds) {
            boundViewports.erase(vpKey);
        }
        for (const auto &[vpKey, worldId] : pendingBindings) {
            boundViewports[vpKey] = worldId;
        }
        for (auto &[worldId, commit] : commitStates) {
            auto &track = worlds[worldId];
            if (commit.replacePendingAdded) {
                track.pendingAdded = std::move(commit.nextPendingAdded);
            }
            if (commit.advanceRev) {
                ++track.emittedRevision;
            }
            if (commit.clearFullSync) {
                track.needsFullSync = false;
            }
            if (commit.clearRemoved) {
                track.pendingRemoved.clear();
            }
            if (commit.addedConsumed > 0u) {
                const size_t n = std::min(commit.addedConsumed, track.pendingAdded.size());
                track.pendingAdded.erase(track.pendingAdded.begin(), track.pendingAdded.begin() + static_cast<ptrdiff_t>(n));
            }
            if (track.pendingAdded.empty() && track.pendingRemoved.empty() && !track.needsFullSync) {
                track.sentRevision = track.latestRevision;
            }
            if (track.resident.empty()) {
                std::erase_if(boundViewports, [&](const auto &entry) { return entry.second == worldId; });
            }
        }
        for (const auto &worldId : worldsToErase) {
            worlds.erase(worldId);
            std::erase_if(boundViewports, [&](const auto &entry) { return entry.second == worldId; });
        }
        return {};
    }

} // namespace sky::terrain
