//
// Created on 2026/12/25.
//

#include <vegetation/adaptor/VegetationRenderSource.h>

#include <aurora/renderer/SceneExtensionRetirementQueue.h>

#include <algorithm>
#include <utility>

namespace sky::vegetation {
    namespace {
        constexpr uint32_t kMaxPacketCellsPerSync = 64u;
        constexpr size_t   kMaxPacketBytesPerSync = 4u * 1024u * 1024u;
        constexpr size_t   kSnapshotOverheadBytes = sizeof(VegetationWindConfig) + sizeof(VegetationRenderConfig) + 64u;
        constexpr size_t   kCellOverheadBytes     = 48u;
    } // namespace

    void VegetationRenderSource::OnCellLoaded(const Uuid &worldId, const VegetationRenderCell &cell)
    {
        if (!worldId) {
            return;
        }
        auto         &track = worlds[worldId];
        if (track.pendingRemoveWorld) {
            track.pendingRemoveWorld = false;
            track.needsFullSync      = true;
        }
        const CellKey key{cell.cellX, cell.cellY};
        track.resident[key] = cell;
        std::erase(track.pendingRemoved, key);
        if (!track.needsFullSync && std::ranges::find(track.pendingAdded, key) == track.pendingAdded.end()) {
            track.pendingAdded.push_back(key);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnCellUnloaded(const Uuid &worldId, int32_t cellX, int32_t cellY)
    {
        const auto it = worlds.find(worldId);
        if (it == worlds.end() || it->second.pendingRemoveWorld) {
            return;
        }
        auto         &track = it->second;
        const CellKey key{cellX, cellY};
        track.resident.erase(key);
        std::erase(track.pendingAdded, key);
        if (!track.needsFullSync && std::ranges::find(track.pendingRemoved, key) == track.pendingRemoved.end()) {
            track.pendingRemoved.push_back(key);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnRenderConfigChanged(const Uuid                   &worldId,
                                                       const VegetationWindConfig   &wind,
                                                       const VegetationRenderConfig &config)
    {
        if (!worldId) {
            return;
        }
        auto &track  = worlds[worldId];
        if (track.pendingRemoveWorld) {
            track.pendingRemoveWorld = false;
            track.needsFullSync      = true;
        }
        track.wind   = wind;
        track.config = config;
        ++track.latestRevision;
    }

    void VegetationRenderSource::OnInteractorsUpdated(const Uuid &worldId, const std::vector<VegetationInteractor> &interactors)
    {
        if (!worldId) {
            return;
        }
        auto &track       = worlds[worldId];
        if (track.pendingRemoveWorld) {
            track.pendingRemoveWorld = false;
            track.needsFullSync      = true;
        }
        track.interactors = interactors;
        if (track.interactors.size() > kMaxVegetationInteractors) {
            track.interactors.resize(kMaxVegetationInteractors);
        }
        ++track.latestRevision;
    }

    void VegetationRenderSource::RemoveWorld(const Uuid &worldId)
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
        track.interactors.clear();
        track.needsFullSync = true;
        ++track.latestRevision;
    }

    void VegetationRenderSource::RequestRetire()
    {
        if (registeredScene.IsValid()) {
            aurora::SceneExtensionRetirementQueue::Get()->Request(id, registeredScene);
        }
        registeredScene = {};
        hostEpoch       = 0u;
        boundViewports.clear();
        std::erase_if(worlds, [](const auto &entry) { return entry.second.pendingRemoveWorld; });
    }

    bool VegetationRenderSource::HasPendingSync() const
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
    VegetationRenderSource::Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context)
    {
        if (!id.IsValid() || !context.scene.IsValid() || !context.hostEpoch) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Vegetation source requires an active renderer"};
        }
        if (context.shaders.mode == aurora::ShaderResourceMode::DEVELOPMENT && !context.shaders.sources) {
            return aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Vegetation host shader resources are unavailable"};
        }

        const bool newSession = registeredScene != context.scene || hostEpoch != context.hostEpoch;
        auto       candidate  = newSession ? std::make_shared<VegetationRenderFeature>(context.shaders) : feature;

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
            VegetationRenderSnapshot clearSnap;
            clearSnap.worldId     = worldId;
            clearSnap.timeSeconds = static_cast<float>(packet.timeSeconds);
            clearSnap.wind        = track.wind;
            clearSnap.config      = track.config;
            clearSnap.resetAll    = true;
            clearSnap.revision    = track.emittedRevision + 1u;
            auto encoded          = EncodeVegetationRenderSnapshot(std::move(clearSnap), targetOutput);
            if (const auto *err = std::get_if<aurora::RendererError>(&encoded)) {
                return *err;
            }
            additions.push_back(std::move(std::get<aurora::FrameExtensionPayload>(encoded)));
            worldsToErase.push_back(worldId);
        }

        struct WorldCommitState {
            bool                 replacePendingAdded = false;
            std::vector<CellKey> nextPendingAdded;
            bool                 clearFullSync       = false;
            size_t               addedConsumed       = 0u;
            bool                 clearRemoved        = false;
            bool                 advanceRev          = false;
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

            VegetationRenderSnapshot delta;
            delta.worldId     = view.world;
            delta.timeSeconds = static_cast<float>(packet.timeSeconds);
            delta.wind        = track.wind;
            delta.config      = track.config;
            delta.interactors = track.interactors;

            auto &commit = commitStates[view.world];

            if (needsFull) {
                // Stage pendingAdded without mutating track until all encodings succeed.
                commit.nextPendingAdded.clear();
                commit.nextPendingAdded.reserve(track.resident.size());
                for (const auto &[key, cell] : track.resident) {
                    commit.nextPendingAdded.push_back(key);
                }
                commit.replacePendingAdded = true;
                commit.clearRemoved        = true;
                commit.clearFullSync       = true;
                commit.advanceRev          = true;

                delta.resetAll        = true;
                size_t estimatedBytes = kSnapshotOverheadBytes + delta.interactors.size() * sizeof(VegetationInteractor);
                for (const auto &key : commit.nextPendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t cellBytes = kCellOverheadBytes + found->second.instances.size() * sizeof(VegetationInstance);
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= kMaxPacketCellsPerSync || estimatedBytes + cellBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += cellBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else if (hasDelta) {
                delta.resetAll        = false;
                delta.removed         = track.pendingRemoved;
                commit.clearRemoved   = true;
                commit.advanceRev     = true;
                size_t estimatedBytes = kSnapshotOverheadBytes + delta.interactors.size() * sizeof(VegetationInteractor) +
                                        delta.removed.size() * sizeof(CellKey);
                for (const auto &key : track.pendingAdded) {
                    const auto found = track.resident.find(key);
                    if (found == track.resident.end()) {
                        ++commit.addedConsumed;
                        continue;
                    }
                    const size_t cellBytes = kCellOverheadBytes + found->second.instances.size() * sizeof(VegetationInstance);
                    if (!delta.addedOrUpdated.empty() &&
                        (delta.addedOrUpdated.size() >= kMaxPacketCellsPerSync || estimatedBytes + cellBytes > kMaxPacketBytesPerSync)) {
                        break;
                    }
                    delta.addedOrUpdated.push_back(found->second);
                    estimatedBytes += cellBytes;
                    ++commit.addedConsumed;
                }
                delta.revision = track.emittedRevision + 1u;
            } else {
                // One-time viewport bind for a second/new viewport observing an already-synced world.
                delta.revision = track.emittedRevision + (commit.advanceRev ? 1u : 0u);
                delta.resetAll = false;
            }

            auto encoded = EncodeVegetationRenderSnapshot(std::move(delta), view.output);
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
                        auto encoded = EncodeVegetationViewportUnbind(targetOutput);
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

    AuroraSceneVegetationAdaptor::~AuroraSceneVegetationAdaptor()
    {
        OnWorldDetached();
    }

    void AuroraSceneVegetationAdaptor::OnWorldAttached(const Uuid &inWorldId)
    {
        worldId = inWorldId;
    }

    void AuroraSceneVegetationAdaptor::OnWorldDetached()
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->RemoveWorld(worldId);
            }
            worldId = {};
        }
    }

    void AuroraSceneVegetationAdaptor::OnCellLoaded(const VegetationRenderCell &cell)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnCellLoaded(worldId, cell);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnCellUnloaded(int32_t cellX, int32_t cellY)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnCellUnloaded(worldId, cellX, cellY);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnRenderConfigChanged(const VegetationWindConfig &wind, const VegetationRenderConfig &config)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnRenderConfigChanged(worldId, wind, config);
            }
        }
    }

    void AuroraSceneVegetationAdaptor::OnInteractorsUpdated(const std::vector<VegetationInteractor> &interactors)
    {
        if (worldId) {
            if (auto locked = source.lock()) {
                locked->OnInteractorsUpdated(worldId, interactors);
            }
        }
    }

} // namespace sky::vegetation
