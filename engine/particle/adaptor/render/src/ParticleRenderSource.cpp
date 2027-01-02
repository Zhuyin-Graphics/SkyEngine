#include <particle/render/ParticleRenderSource.h>

#include <aurora/renderer/RenderResourceHost.h>
#include <core/logger/Logger.h>
#include <particle/render/ParticleRenderPayload.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>

namespace sky::particle {
    namespace {
        constexpr uint32_t kMaxAssetMeshVertices = 16380u; // multiple of 3 (triangles)

        std::vector<Vector4> ExtractMeshVerticesFromCpuGeometry(const aurora::CpuPickableGeometry &cpu)
        {
            if (cpu.positions.empty() || cpu.indices.empty()) {
                return {};
            }
            const aurora::CpuSubMeshRange range =
                cpu.subMeshes.empty() ? aurora::CpuSubMeshRange{.firstIndex = 0u, .indexCount = static_cast<uint32_t>(cpu.indices.size())}
                                      : cpu.subMeshes.front();
            const uint32_t indexCount = std::min(range.indexCount, kMaxAssetMeshVertices);
            const uint32_t triCount   = indexCount / 3u;
            if (triCount == 0u || range.firstIndex > cpu.indices.size() || indexCount > cpu.indices.size() - range.firstIndex) {
                return {};
            }
            const bool hasNormals = (cpu.normals.size() == cpu.positions.size());
            const bool hasUvs     = (cpu.uvs.size() == cpu.positions.size());
            std::vector<Vector4> verts;
            verts.reserve(static_cast<size_t>(triCount) * 6u);
            for (uint32_t t = 0u; t < triCount; ++t) {
                const auto fetchIdx = [&](uint32_t k) -> uint64_t {
                    return static_cast<uint64_t>(cpu.indices[range.firstIndex + k]) + range.vertexOffset;
                };
                const auto fetchPos = [&](uint64_t idx) -> Vector3 {
                    return idx < cpu.positions.size() ? cpu.positions[static_cast<size_t>(idx)] : Vector3{0.f, 0.f, 0.f};
                };
                const uint64_t i0 = fetchIdx(t * 3u + 0u);
                const uint64_t i1 = fetchIdx(t * 3u + 1u);
                const uint64_t i2 = fetchIdx(t * 3u + 2u);
                const Vector3  p0 = fetchPos(i0);
                const Vector3  p1 = fetchPos(i1);
                const Vector3  p2 = fetchPos(i2);
                const Vector3  e1{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z};
                const Vector3  e2{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
                Vector3        fn{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                const float    l = std::sqrt(fn.x * fn.x + fn.y * fn.y + fn.z * fn.z);
                fn               = (l > 1e-6f) ? Vector3{fn.x / l, fn.y / l, fn.z / l} : Vector3{0.f, 1.f, 0.f};

                const auto fetchNorm = [&](uint64_t idx) -> Vector3 {
                    if (!hasNormals || idx >= cpu.normals.size())
                        return fn;
                    const Vector3 &n = cpu.normals[static_cast<size_t>(idx)];
                    if (!std::isfinite(n.x) || !std::isfinite(n.y) || !std::isfinite(n.z))
                        return fn;
                    const float nl = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
                    return (nl > 1e-6f) ? Vector3{n.x / nl, n.y / nl, n.z / nl} : fn;
                };
                const auto fetchUv = [&](uint64_t idx) -> Vector2 {
                    if (!hasUvs || idx >= cpu.uvs.size())
                        return {0.f, 0.f};
                    const Vector2 &uv = cpu.uvs[static_cast<size_t>(idx)];
                    return (std::isfinite(uv.x) && std::isfinite(uv.y)) ? uv : Vector2{0.f, 0.f};
                };

                const Vector3 n0 = fetchNorm(i0), n1 = fetchNorm(i1), n2 = fetchNorm(i2);
                const Vector2 uv0 = fetchUv(i0), uv1 = fetchUv(i1), uv2 = fetchUv(i2);
                verts.push_back({p0.x, p0.y, p0.z, uv0.x});
                verts.push_back({n0.x, n0.y, n0.z, uv0.y});
                verts.push_back({p1.x, p1.y, p1.z, uv1.x});
                verts.push_back({n1.x, n1.y, n1.z, uv1.y});
                verts.push_back({p2.x, p2.y, p2.z, uv2.x});
                verts.push_back({n2.x, n2.y, n2.z, uv2.y});
            }
            return verts;
        }
    } // namespace

    void ParticleRenderSource::Submit(std::shared_ptr<const ParticleRenderFrame> frame)
    {
        if (!frame || !frame->world)
            return;
        auto &pending = pendingGpuByWorld[frame->world];
        for (const auto &gpu : frame->gpuFrames) {
            if (!gpu.instanceId)
                continue;
            auto &acc = pending[gpu.instanceId];
            if (gpu.resetRequested) {
                acc                = {};
                acc.resetRequested = true;
            }
            const uint32_t cap        = std::max(1u, gpu.frameHeader.capacity);
            const uint64_t summed     = static_cast<uint64_t>(acc.spawnCount) + gpu.frameHeader.spawnCount;
            acc.spawnCount            = static_cast<uint32_t>(std::min<uint64_t>(cap, summed));
            if (gpu.simulateThisFrame)
                acc.accumulatedDt = std::min(acc.accumulatedDt + std::max(0.f, gpu.frameHeader.emitterVelocityDt.w), 0.1f);
            acc.simulate = acc.simulate || gpu.simulateThisFrame;
            const auto sameRuleConfig = [](const GpuSubEmitterSpawnHeader &a, const GpuSubEmitterSpawnHeader &b) noexcept {
                return a.triggerFilter == b.triggerFilter && a.spawnPerEvent == b.spawnPerEvent && a.inheritColor == b.inheritColor &&
                       a.probability == b.probability && a.inheritVel == b.inheritVel && a.inheritSize == b.inheritSize;
            };
            for (const auto &link : gpu.incomingSubEmitters) {
                if (link.sourceInstanceId) {
                    // Deduplicate by logical link identity (excluding per-tick ruleSeed) so coalesced ticks never multiply GPU sub-emitter passes.
                    const auto it = std::find_if(acc.incomingSubEmitters.begin(), acc.incomingSubEmitters.end(), [&](const auto &ex) {
                        return ex.sourceInstanceId == link.sourceInstanceId && sameRuleConfig(ex.rule, link.rule);
                    });
                    if (it == acc.incomingSubEmitters.end())
                        acc.incomingSubEmitters.push_back(link);
                    else
                        it->rule = link.rule;
                } else if (!link.cpuEvents.empty()) {
                    const auto it = std::find_if(acc.incomingSubEmitters.begin(), acc.incomingSubEmitters.end(), [&](const auto &ex) {
                        return !ex.sourceInstanceId && sameRuleConfig(ex.rule, link.rule);
                    });
                    if (it == acc.incomingSubEmitters.end()) {
                        acc.incomingSubEmitters.push_back(link);
                    } else {
                        const size_t avail = (it->cpuEvents.size() < MAX_PARTICLE_EVENTS_PER_FRAME)
                                                 ? (MAX_PARTICLE_EVENTS_PER_FRAME - it->cpuEvents.size())
                                                 : 0u;
                        const size_t take  = std::min(avail, link.cpuEvents.size());
                        it->cpuEvents.insert(it->cpuEvents.end(), link.cpuEvents.begin(), link.cpuEvents.begin() + static_cast<ptrdiff_t>(take));
                        it->rule.eventCount = static_cast<uint32_t>(it->cpuEvents.size());
                    }
                }
            }
        }
        frames[frame->world] = std::move(frame);
    }

    ParticleRenderSource::~ParticleRenderSource()
    {
        ClearMeshCache();
    }

    void ParticleRenderSource::ClearMeshCache()
    {
        for (auto &[idKey, entry] : meshCache) {
            if (entry.subscribedMesh.IsValid()) {
                (void)entry.subscribedMesh.UnsubscribeCpuGeometry();
            }
        }
        meshCache.clear();
    }

    void ParticleRenderSource::RequestRetire()
    {
        views.clear();
        pendingGpuByWorld.clear();
        consumedGpuRevisionByWorld.clear();
        ClearMeshCache();
        retainedTextures.clear();
        whiteTexture = {};
        whiteKey     = {};
        gpuCapsReady.store(false, std::memory_order_relaxed);
        session.RequestRetire();
    }

    void ParticleRenderSource::RemoveWorld(const Uuid &world)
    {
        frames.erase(world);
        pendingGpuByWorld.erase(world);
        consumedGpuRevisionByWorld.erase(world);

        std::vector<Uuid> activeMeshes;
        for (const auto &[worldId, frame] : frames) {
            if (!frame)
                continue;
            for (const auto &cpu : frame->cpuFrames) {
                for (const auto &r : cpu.renderers) {
                    if (r.type == ParticleRendererType::MESH && r.mesh)
                        activeMeshes.push_back(r.mesh);
                }
            }
            for (const auto &gpu : frame->gpuFrames) {
                for (const auto &r : gpu.renderers) {
                    if (r.type == ParticleRendererType::MESH && r.mesh)
                        activeMeshes.push_back(r.mesh);
                }
            }
        }
        for (auto it = meshCache.begin(); it != meshCache.end();) {
            if (std::find(activeMeshes.begin(), activeMeshes.end(), it->first) == activeMeshes.end()) {
                if (it->second.subscribedMesh.IsValid()) {
                    (void)it->second.subscribedMesh.UnsubscribeCpuGeometry();
                }
                it = meshCache.erase(it);
            } else {
                ++it;
            }
        }
    }

    bool ParticleRenderSource::GetView(const Uuid &world, ParticleViewInfo &value) const
    {
        const auto found = views.find(world);
        if (found == views.end() || found->second.empty())
            return false;
        value = found->second.front().info;
        return value.valid;
    }

    std::vector<ParticleViewInfo> ParticleRenderSource::GetViews(const Uuid &world) const
    {
        std::vector<ParticleViewInfo> result;
        if (const auto found = views.find(world); found != views.end()) {
            for (const auto &binding : found->second)
                result.push_back(binding.info);
        }
        return result;
    }

    ParticleGpuCapabilities ParticleRenderSource::GetCapabilities() const noexcept
    {
        const bool ready = gpuCapsReady.load(std::memory_order_relaxed);
        return ParticleGpuCapabilities{ready, ready, ready, ready};
    }

    std::optional<aurora::RendererError> ParticleRenderSource::BuildAdditions(
        const aurora::SceneExtensionSourceContext                       &context,
        bool                                                             newSession,
        aurora::FramePacket                                             &additions,
        std::unordered_map<Uuid, std::vector<ViewBinding>>              &nextViews,
        std::vector<std::shared_ptr<const aurora::SceneImageResources>> &nextRetainedTextures,
        std::unordered_map<Uuid, std::vector<Uuid>>                     &emittedGpuByWorld,
        std::unordered_map<Uuid, CachedParticleMesh>                    &stagedMeshes,
        std::vector<Uuid>                                               &usedMeshIds)
    {
        enum class ResourcePrepOutcome : uint8_t { Ready, SkippedAssetError, FatalError };

        const auto ensureTexture = [&](const Uuid &texId, std::vector<ParticleRenderTexture> &textures,
                                       aurora::RendererError &outError) -> ResourcePrepOutcome {
            if (std::any_of(textures.begin(), textures.end(), [&](const auto &e) { return e.id == texId; }))
                return ResourcePrepOutcome::Ready;
            aurora::RenderResourceKey key;
            if (texId) {
                if (!context.resources) {
                    outError = aurora::RendererError{aurora::RendererErrorCode::NOT_READY, "Particle image source is unavailable"};
                    return ResourcePrepOutcome::FatalError;
                }
                const auto resolved = context.resources->ResolveImage(texId, context.renderer, aurora::SceneImageUsage::MATERIAL);
                if (const auto *error = std::get_if<aurora::RendererError>(&resolved)) {
                    outError = *error;
                    return ResourcePrepOutcome::SkippedAssetError;
                }
                const auto *ready = std::get_if<std::shared_ptr<const aurora::SceneImageResources>>(&resolved);
                if (!ready || !*ready)
                    return ResourcePrepOutcome::Ready;
                key = (*ready)->resource;
                nextRetainedTextures.push_back(*ready);
            } else {
                const aurora::RenderResourceKey fallbackKey{whiteId, 1u, 3u};
                if (!whiteTexture.IsValid() || !whiteKey.product) {
                    whiteTexture = {};
                    whiteKey     = {};
                    if (auto host = context.resources ? context.resources->GetResourceHost() : nullptr; host && !host->IsClosed()) {
                        aurora::DecodedTextureData decoded;
                        decoded.desc.imageType   = aurora::ImageType::IMAGE_2D;
                        decoded.desc.format      = aurora::PixelFormat::RGBA8_UNORM;
                        decoded.desc.extent      = {1u, 1u, 1u};
                        decoded.desc.mipLevels   = 1u;
                        decoded.desc.arrayLayers = 1u;
                        decoded.desc.samples     = aurora::SampleCount::X1;
                        decoded.desc.usage       = aurora::ImageUsageFlagBit::SAMPLED | aurora::ImageUsageFlagBit::TRANSFER_DST;
                        decoded.desc.memory      = aurora::MemoryType::GPU_ONLY;
                        decoded.mips.push_back(aurora::DecodedImageMip{
                            .mipLevel = 0u, .arrayLayer = 0u, .extent = {1u, 1u, 1u}, .rowPitch = 4u, .bytes = {255u, 255u, 255u, 255u}});
                        auto created = host->CreateTextureWithMetadata(std::move(decoded), whiteId, 1u, 3u);
                        if (created.IsValid()) {
                            whiteTexture = std::move(created);
                            whiteKey     = fallbackKey;
                        }
                    }
                }
                key = whiteKey.product ? whiteKey : fallbackKey;
            }
            textures.push_back({texId, key});
            return ResourcePrepOutcome::Ready;
        };

        const auto ensureMesh = [&](const Uuid &meshId, std::vector<ParticleRenderMesh> &meshes,
                                    aurora::RendererError &outError) -> ResourcePrepOutcome {
            if (!meshId || std::any_of(meshes.begin(), meshes.end(), [&](const auto &m) { return m.id == meshId; }))
                return ResourcePrepOutcome::Ready;
            if (!context.resources)
                return ResourcePrepOutcome::Ready;
            const auto resolved = context.resources->ResolveMeshGeometry(meshId, context.renderer);
            if (const auto *error = std::get_if<aurora::RendererError>(&resolved)) {
                outError = *error;
                return ResourcePrepOutcome::SkippedAssetError;
            }
            const auto *ready = std::get_if<aurora::SceneMeshGeometryHandle>(&resolved);
            if (!ready || !ready->mesh.IsValid())
                return ResourcePrepOutcome::Ready;
            const uint64_t rev = ready->revision;

            CachedParticleMesh *ent = nullptr;
            if (const auto stagedIt = stagedMeshes.find(meshId); stagedIt != stagedMeshes.end()) {
                if (stagedIt->second.subscribedMesh.GetHandle() != ready->mesh.GetHandle()) {
                    if (stagedIt->second.subscribedMesh.IsValid()) {
                        (void)stagedIt->second.subscribedMesh.UnsubscribeCpuGeometry();
                    }
                    stagedIt->second.subscribedMesh = ready->mesh;
                    (void)stagedIt->second.subscribedMesh.SubscribeCpuGeometry();
                    stagedIt->second.vertices.reset();
                }
                ent = &stagedIt->second;
            } else if (!newSession) {
                if (const auto cacheIt = meshCache.find(meshId);
                    cacheIt != meshCache.end() && cacheIt->second.subscribedMesh.GetHandle() == ready->mesh.GetHandle()) {
                    ent = &cacheIt->second;
                }
            }
            if (!ent) {
                // Stage new subscriptions separately so failed Append calls can roll back without leaking subscriptions.
                CachedParticleMesh nextEnt{};
                nextEnt.subscribedMesh = ready->mesh;
                (void)nextEnt.subscribedMesh.SubscribeCpuGeometry();
                ent = &stagedMeshes.emplace(meshId, std::move(nextEnt)).first->second;
            }
            if (std::find(usedMeshIds.begin(), usedMeshIds.end(), meshId) == usedMeshIds.end())
                usedMeshIds.push_back(meshId);
            if (ent->revision != rev || !ent->vertices || ent->vertices->empty()) {
                if (const auto cpu = ent->subscribedMesh.GetCpuGeometry()) {
                    auto extracted = ExtractMeshVerticesFromCpuGeometry(*cpu);
                    if (!extracted.empty()) {
                        ent->vertices = std::make_shared<const std::vector<Vector4>>(std::move(extracted));
                    } else {
                        ent->vertices.reset();
                    }
                    ent->revision = rev;
                }
            }
            if (ent->vertices && !ent->vertices->empty()) {
                meshes.push_back({meshId, ent->vertices});
            }
            return ResourcePrepOutcome::Ready;
        };

        for (const auto &view : context.views) {
            if (!view.world || !view.output.IsValid() || !std::isfinite(view.cameraPosition.x) || !std::isfinite(view.cameraPosition.y) ||
                !std::isfinite(view.cameraPosition.z))
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Particle source view is invalid"};
            auto &worldViews = nextViews[view.world];
            if (worldViews.size() >= MAX_PARTICLE_VIEWS_PER_WORLD ||
                std::any_of(worldViews.begin(), worldViews.end(), [&](const auto &item) { return item.output == view.output; }))
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Duplicate or excessive Particle views"};

            Uuid identity;
            if (!newSession) {
                if (const auto old = views.find(view.world); old != views.end()) {
                    const auto binding =
                        std::find_if(old->second.begin(), old->second.end(), [&](const auto &item) { return item.output == view.output; });
                    if (binding != old->second.end())
                        identity = binding->info.id;
                }
            }
            if (!identity)
                identity = Uuid::Create();
            worldViews.push_back({view.output, {view.cameraPosition, true, identity}});

            const auto found = frames.find(view.world);
            if (found == frames.end())
                continue;

            std::vector<ParticleRenderTexture> textures;
            std::vector<ParticleRenderMesh>    meshes;

            const auto prepareRenderers = [&](const std::vector<CompiledRenderer> &renderers, aurora::RendererError &outError) -> ResourcePrepOutcome {
                for (const auto &r : renderers) {
                    if (r.type != ParticleRendererType::SPRITE && r.type != ParticleRendererType::RIBBON && r.type != ParticleRendererType::MESH)
                        continue;
                    if (const auto status = ensureTexture(r.texture, textures, outError); status != ResourcePrepOutcome::Ready)
                        return status;
                    if (r.type == ParticleRendererType::MESH) {
                        if (const auto status = ensureTexture(Uuid{}, textures, outError); status != ResourcePrepOutcome::Ready)
                            return status;
                        if (r.mesh) {
                            if (const auto status = ensureMesh(r.mesh, meshes, outError); status != ResourcePrepOutcome::Ready)
                                return status;
                        }
                    }
                }
                return ResourcePrepOutcome::Ready;
            };

            const ParticleRenderFrame &sourceFrame = *found->second;
            ParticleRenderFrame        filteredFrame;
            filteredFrame.world    = sourceFrame.world;
            filteredFrame.revision = sourceFrame.revision;
            filteredFrame.cpuFrames.reserve(sourceFrame.cpuFrames.size());
            filteredFrame.gpuFrames.reserve(sourceFrame.gpuFrames.size());

            for (const auto &cpu : sourceFrame.cpuFrames) {
                if ((cpu.view && cpu.view != identity) || cpu.states.empty())
                    continue;
                aurora::RendererError err;
                const auto            status = prepareRenderers(cpu.renderers, err);
                if (status == ResourcePrepOutcome::FatalError)
                    return err;
                if (status == ResourcePrepOutcome::SkippedAssetError) {
                    LOG_W("ParticleRender", "Skipping particle CPU instance due to asset error: %s", err.message.c_str());
                    continue;
                }
                filteredFrame.cpuFrames.push_back(cpu);
            }
            for (const auto &gpu : sourceFrame.gpuFrames) {
                if ((gpu.view && gpu.view != identity) || !gpu.instanceId)
                    continue;
                aurora::RendererError err;
                const auto            status = prepareRenderers(gpu.renderers, err);
                if (status == ResourcePrepOutcome::FatalError)
                    return err;
                if (status == ResourcePrepOutcome::SkippedAssetError) {
                    LOG_W("ParticleRender", "Skipping particle GPU instance due to asset error: %s", err.message.c_str());
                    continue;
                }
                filteredFrame.gpuFrames.push_back(gpu);
            }

            const auto pendIt     = pendingGpuByWorld.find(view.world);
            const auto consumedIt = consumedGpuRevisionByWorld.find(view.world);
            auto      &emittedIds = emittedGpuByWorld[view.world];
            if (!filteredFrame.gpuFrames.empty()) {
                const bool hasPending = (pendIt != pendingGpuByWorld.end() && !pendIt->second.empty());
                const bool alreadyConsumed =
                    (!hasPending && consumedIt != consumedGpuRevisionByWorld.end() && consumedIt->second == filteredFrame.revision);
                for (auto &gpu : filteredFrame.gpuFrames) {
                    const bool emittedInPriorView =
                        std::find(emittedIds.begin(), emittedIds.end(), gpu.instanceId) != emittedIds.end();
                    if (emittedInPriorView || alreadyConsumed) {
                        // Prevent multi-viewport or paused frames from re-triggering one-shot GPU resets, spawns, or sub-emitter bursts.
                        gpu.resetRequested                  = false;
                        gpu.simulateThisFrame               = false;
                        gpu.frameHeader.spawnCount          = 0u;
                        gpu.frameHeader.emitterVelocityDt.w = 0.f;
                        gpu.incomingSubEmitters.clear();
                    } else if (hasPending) {
                        const auto accIt = pendIt->second.find(gpu.instanceId);
                        if (accIt != pendIt->second.end()) {
                            gpu.frameHeader.spawnCount          = accIt->second.spawnCount;
                            gpu.frameHeader.emitterVelocityDt.w = accIt->second.accumulatedDt;
                            gpu.resetRequested                  = gpu.resetRequested || accIt->second.resetRequested;
                            gpu.simulateThisFrame               = gpu.simulateThisFrame || accIt->second.simulate;
                            if (!accIt->second.incomingSubEmitters.empty())
                                gpu.incomingSubEmitters = accIt->second.incomingSubEmitters;
                        }
                    }
                }
            }

            auto encoded = EncodeParticleRenderSnapshot(std::move(filteredFrame), view.output, textures, identity, meshes);
            if (const auto *error = std::get_if<aurora::RendererError>(&encoded))
                return *error;
            auto                        payload = std::move(std::get<aurora::FrameExtensionPayload>(encoded));
            ParticleRenderPayloadReader checkReader(payload);
            const uint32_t              cpuCnt = checkReader.CpuCount();
            const uint32_t              gpuCnt = checkReader.GpuCount();
            if (gpuCnt > 0u) {
                DecodedCpuEmitterRecord cpuSkip;
                while (checkReader.NextCpu(cpuSkip)) {
                }
                DecodedGpuEmitterRecord gpuRec;
                while (checkReader.NextGpu(gpuRec)) {
                    if (std::find(emittedIds.begin(), emittedIds.end(), gpuRec.instanceId) == emittedIds.end())
                        emittedIds.push_back(gpuRec.instanceId);
                }
            }
            if (cpuCnt > 0u || gpuCnt > 0u)
                additions.extensions.push_back(std::move(payload));
        }
        return {};
    }

    void ParticleRenderSource::MergeAdditions(aurora::FramePacket &packet, aurora::FramePacket &&additions)
    {
        packet.commands.insert(packet.commands.end(), std::make_move_iterator(additions.commands.begin()),
                               std::make_move_iterator(additions.commands.end()));
        packet.extensions.insert(packet.extensions.end(), std::make_move_iterator(additions.extensions.begin()),
                                 std::make_move_iterator(additions.extensions.end()));
        packet.featureCommands.insert(packet.featureCommands.end(), std::make_move_iterator(additions.featureCommands.begin()),
                                      std::make_move_iterator(additions.featureCommands.end()));
    }

    std::optional<aurora::RendererError> ParticleRenderSource::Append(aurora::FramePacket &packet, const aurora::SceneExtensionSourceContext &context)
    {
        auto began = session.BeginAppend(context, [](const aurora::ShaderResources &shaders) {
            return std::make_shared<ParticleRenderFeature>(shaders);
        });
        if (const auto *error = std::get_if<aurora::RendererError>(&began))
            return *error;
        const auto &activeSession = std::get<aurora::SceneExtensionSessionHelper<ParticleRenderFeature>::Session>(began);
        const bool  newSession    = activeSession.isNewSession;

        aurora::FramePacket additions;

        std::unordered_map<Uuid, std::vector<ViewBinding>>              nextViews;
        std::vector<std::shared_ptr<const aurora::SceneImageResources>> nextRetainedTextures;
        std::unordered_map<Uuid, std::vector<Uuid>>                     emittedGpuByWorld;
        std::unordered_map<Uuid, CachedParticleMesh>                    stagedMeshes;
        std::vector<Uuid>                                               usedMeshIds;
        const auto                      prevWhiteTexture = whiteTexture;
        const aurora::RenderResourceKey prevWhiteKey     = whiteKey;
        if (newSession) {
            whiteTexture = {};
            whiteKey     = {};
        }
        if (auto error = BuildAdditions(context, newSession, additions, nextViews, nextRetainedTextures, emittedGpuByWorld, stagedMeshes, usedMeshIds)) {
            whiteTexture = prevWhiteTexture;
            whiteKey     = prevWhiteKey;
            for (auto &[mid, entry] : stagedMeshes) {
                if (entry.subscribedMesh.IsValid()) {
                    (void)entry.subscribedMesh.UnsubscribeCpuGeometry();
                }
            }
            return error;
        }

        if (newSession) {
            ClearMeshCache();
        }
        for (auto &[mid, entry] : stagedMeshes) {
            if (const auto prev = meshCache.find(mid); prev != meshCache.end() && prev->second.subscribedMesh.IsValid()) {
                (void)prev->second.subscribedMesh.UnsubscribeCpuGeometry();
            }
            meshCache[mid] = std::move(entry);
        }
        session.Commit(packet, context, activeSession);
        MergeAdditions(packet, std::move(additions));
        for (const auto &[worldId, worldViews] : nextViews) {
            if (worldViews.empty())
                continue;
            const auto emIt = emittedGpuByWorld.find(worldId);
            if (const auto pendIt = pendingGpuByWorld.find(worldId); pendIt != pendingGpuByWorld.end() && emIt != emittedGpuByWorld.end()) {
                for (const Uuid &instId : emIt->second)
                    pendIt->second.erase(instId);
                if (pendIt->second.empty())
                    pendingGpuByWorld.erase(pendIt);
            }
            if (const auto frameIt = frames.find(worldId);
                frameIt != frames.end() && frameIt->second && !pendingGpuByWorld.contains(worldId))
                consumedGpuRevisionByWorld[worldId] = frameIt->second->revision;
        }
        for (auto it = meshCache.begin(); it != meshCache.end();) {
            if (std::find(usedMeshIds.begin(), usedMeshIds.end(), it->first) == usedMeshIds.end()) {
                if (it->second.subscribedMesh.IsValid()) {
                    (void)it->second.subscribedMesh.UnsubscribeCpuGeometry();
                }
                it = meshCache.erase(it);
            } else {
                ++it;
            }
        }
        const bool backendSupportsGpu = (context.renderer.backend == aurora::API::VULKAN || context.renderer.backend == aurora::API::DX12 ||
                                         context.renderer.backend == aurora::API::METAL);
        gpuCapsReady.store(backendSupportsGpu, std::memory_order_relaxed);

        views            = std::move(nextViews);
        retainedTextures = std::move(nextRetainedTextures);
        return {};
    }

} // namespace sky::particle
