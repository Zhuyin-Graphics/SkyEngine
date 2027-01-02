#include <particle/render/ParticleRenderPayload.h>

#include <particle/ParticleRenderTypes.h>
#include <particle/ParticleState.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <variant>

namespace sky::particle {
    namespace {
        constexpr uint32_t MAX_RECORD_COUNT    = 16384u;
        constexpr uint32_t MAX_MESH_VEC4_COUNT = 16384u * 2u; // up to 16k vertices (2 float4s/vertex)

        bool IsFiniteMatrix4(const Matrix4 &m) noexcept
        {
            for (const float v : m.v) {
                if (!std::isfinite(v))
                    return false;
            }
            return true;
        }

        bool IsFiniteVec4(const Vector4 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        bool ValidateParticleStates(std::span<const ParticleState> states) noexcept
        {
            for (const auto &s : states) {
                if (!std::isfinite(s.position.x) || !std::isfinite(s.position.y) || !std::isfinite(s.position.z) || !std::isfinite(s.age) ||
                    !std::isfinite(s.velocity.x) || !std::isfinite(s.velocity.y) || !std::isfinite(s.velocity.z) || !std::isfinite(s.lifetime) ||
                    !std::isfinite(s.color.r) || !std::isfinite(s.color.g) || !std::isfinite(s.color.b) || !std::isfinite(s.color.a) ||
                    !std::isfinite(s.size) || !std::isfinite(s.rotation) || !std::isfinite(s.angularVelocity) || !std::isfinite(s.subUv))
                    return false;
            }
            return true;
        }

        bool ValidateSnapshotRenderers(const std::vector<ParticleFrameSnapshot::RendererEntry> &renderers,
                                       size_t                                                   resourceCount,
                                       bool                                                     validateValues) noexcept
        {
            if (renderers.size() > MAX_PARTICLE_RENDERERS)
                return false;
            for (const auto &r : renderers) {
                const size_t meshSize = r.meshVertices ? r.meshVertices->size() : 0u;
                if (static_cast<uint32_t>(r.type) >= static_cast<uint32_t>(ParticleRendererType::END) ||
                    static_cast<uint32_t>(r.blend) >= static_cast<uint32_t>(ParticleBlendMode::END) || r.paramBlock.size() > 64u ||
                    meshSize > MAX_MESH_VEC4_COUNT || (meshSize % 6u) != 0u)
                    return false;
                if (r.textureResourceIndex != UINT32_MAX && r.textureResourceIndex >= resourceCount)
                    return false;
                if (validateValues) {
                    for (const auto &v : r.paramBlock) {
                        if (!IsFiniteVec4(v))
                            return false;
                    }
                    if (r.meshVertices) {
                        for (const auto &v : *r.meshVertices) {
                            if (!IsFiniteVec4(v))
                                return false;
                        }
                    }
                }
            }
            return true;
        }

        void PopulateDecodedRenderers(const std::vector<ParticleFrameSnapshot::RendererEntry> &src,
                                      std::vector<ParticleDecodedRenderer>                    &out)
        {
            out.clear();
            out.reserve(src.size());
            for (const auto &entry : src) {
                ParticleDecodedRenderer r;
                r.rendererIndex        = entry.rendererIndex;
                r.type                 = entry.type;
                r.blend                = entry.blend;
                r.textureResourceIndex = entry.textureResourceIndex;
                r.paramBlockBytes      = std::as_bytes(std::span{entry.paramBlock});
                r.meshVertexBytes      = entry.meshVertices ? std::as_bytes(std::span{*entry.meshVertices}) : std::span<const std::byte>{};
                out.push_back(r);
            }
        }
    } // namespace

    std::optional<aurora::RendererError> ValidateParticleRenderPayload(const aurora::FrameExtensionPayload &payload, bool validateValues)
    {
        const auto invalid = [] { return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid particle render payload"}; };
        if (payload.outputs.size() != 1u || !payload.outputs.front().IsValid() || payload.resources.size() > 1024u)
            return invalid();
        if (!payload.bytes.empty())
            return invalid();

        const auto *snap = aurora::CastExtensionSnapshot<ParticleFrameSnapshot>(payload.snapshot);
        if (!snap || snap->cpuEntries.size() > MAX_RECORD_COUNT || snap->gpuEntries.size() > MAX_RECORD_COUNT)
            return invalid();

        for (const auto &cpu : snap->cpuEntries) {
            if (static_cast<uint32_t>(cpu.simSpace) >= static_cast<uint32_t>(ParticleSimSpace::END) || cpu.subUvColumns == 0u ||
                cpu.subUvColumns > MAX_PARTICLE_SUB_UV_DIMENSION || cpu.subUvRows == 0u || cpu.subUvRows > MAX_PARTICLE_SUB_UV_DIMENSION ||
                cpu.states.empty() ||
                (validateValues &&
                 (!std::isfinite(cpu.elapsedTime) || !IsFiniteMatrix4(cpu.emitterToWorld) || !ValidateParticleStates(cpu.states))))
                return invalid();
            if (!ValidateSnapshotRenderers(cpu.renderers, payload.resources.size(), validateValues))
                return invalid();
        }

        std::unordered_set<Uuid> seenGpuIds;
        seenGpuIds.reserve(snap->gpuEntries.size());
        for (const auto &gpu : snap->gpuEntries) {
            if (!gpu.instanceId || !seenGpuIds.insert(gpu.instanceId).second || gpu.frameHeader.capacity == 0u ||
                gpu.frameHeader.capacity > MAX_PARTICLE_CAPACITY || gpu.frameHeader.simSpace >= static_cast<uint32_t>(ParticleSimSpace::END) ||
                gpu.frameHeader.subUvCols == 0u || gpu.frameHeader.subUvCols > MAX_PARTICLE_SUB_UV_DIMENSION || gpu.frameHeader.subUvRows == 0u ||
                gpu.frameHeader.subUvRows > MAX_PARTICLE_SUB_UV_DIMENSION || gpu.frameHeader.maxEventsOut > MAX_PARTICLE_EVENTS_PER_FRAME ||
                gpu.dynamicArena.size() > 1024u || gpu.incomingSubEmitters.size() > MAX_PARTICLE_SUB_EMITTERS * 4u)
                return invalid();
            if (validateValues) {
                if (!std::isfinite(gpu.warmupSubDt) || !IsFiniteMatrix4(gpu.frameHeader.emitterToWorld) ||
                    !IsFiniteMatrix4(gpu.frameHeader.worldToEmitter) || !IsFiniteVec4(gpu.frameHeader.emitterVelocityDt) ||
                    !IsFiniteVec4(gpu.frameHeader.timing))
                    return invalid();
                for (const auto &v : gpu.dynamicArena) {
                    if (!IsFiniteVec4(v))
                        return invalid();
                }
            }
            if (gpu.program) {
                const auto &prog = *gpu.program;
                if (prog.capacity == 0u || prog.capacity > MAX_PARTICLE_CAPACITY || prog.subUvColumns == 0u ||
                    prog.subUvColumns > MAX_PARTICLE_SUB_UV_DIMENSION || prog.subUvRows == 0u || prog.subUvRows > MAX_PARTICLE_SUB_UV_DIMENSION ||
                    prog.opStream.size() > MAX_PARTICLE_OPS_PER_EMITTER || prog.paramArena.size() > 65536u ||
                    prog.lutAtlas.width != PARTICLE_LUT_WIDTH || prog.lutAtlas.rowCount > 512u ||
                    gpu.frameHeader.spawnOpOffset > prog.opStream.size() ||
                    gpu.frameHeader.spawnOpCount > prog.opStream.size() - gpu.frameHeader.spawnOpOffset ||
                    gpu.frameHeader.solverOpOffset > prog.opStream.size() ||
                    gpu.frameHeader.solverOpCount > prog.opStream.size() - gpu.frameHeader.solverOpOffset ||
                    prog.lutAtlas.texels.size() != static_cast<size_t>(prog.lutAtlas.rowCount) * prog.lutAtlas.width)
                    return invalid();
                if (validateValues) {
                    for (const auto &v : prog.paramArena) {
                        if (!IsFiniteVec4(v))
                            return invalid();
                    }
                    for (const auto &v : prog.lutAtlas.texels) {
                        if (!IsFiniteVec4(v))
                            return invalid();
                    }
                }
            }
            for (const auto &link : gpu.incomingSubEmitters) {
                if (link.cpuEvents.size() > MAX_PARTICLE_EVENTS_PER_FRAME ||
                    link.header.triggerFilter >= static_cast<uint32_t>(ParticleEventTrigger::END) ||
                    link.header.spawnPerEvent > MAX_PARTICLE_CAPACITY)
                    return invalid();
                if (validateValues) {
                    if (!std::isfinite(link.header.probability) || link.header.probability < 0.f || link.header.probability > 1.f ||
                        !std::isfinite(link.header.inheritVel) || !std::isfinite(link.header.inheritSize) || link.header.inheritSize < 0.f)
                        return invalid();
                    for (const auto &ev : link.cpuEvents) {
                        if (!IsFiniteVec4(ev.positionSize) || !IsFiniteVec4(ev.velocityAge) || !IsFiniteVec4(ev.color) ||
                            ev.trigger >= static_cast<uint32_t>(ParticleEventTrigger::END))
                            return invalid();
                    }
                }
            }
            if (!ValidateSnapshotRenderers(gpu.renderers, payload.resources.size(), validateValues))
                return invalid();
        }
        return {};
    }

    ParticleRenderPayloadReader::ParticleRenderPayloadReader(const aurora::FrameExtensionPayload &payload)
    {
        if (!payload.bytes.empty()) {
            return;
        }
        if (const auto *snap = aurora::CastExtensionSnapshot<ParticleFrameSnapshot>(payload.snapshot)) {
            snapshot      = snap;
            worldRevision = snap->worldRevision;
            cpuRemaining  = static_cast<uint32_t>(snap->cpuEntries.size());
            gpuRemaining  = static_cast<uint32_t>(snap->gpuEntries.size());
        }
    }

    bool ParticleRenderPayloadReader::NextCpu(DecodedCpuEmitterRecord &out)
    {
        if (!snapshot || cpuRemaining == 0u || cpuCursor >= snapshot->cpuEntries.size())
            return false;
        const auto &src    = snapshot->cpuEntries[cpuCursor++];
        out.instanceId     = src.instanceId;
        out.simSpace       = src.simSpace;
        out.subUvColumns   = src.subUvColumns;
        out.subUvRows      = src.subUvRows;
        out.elapsedTime    = src.elapsedTime;
        out.emitterToWorld = src.emitterToWorld;
        out.stateCount     = static_cast<uint32_t>(src.states.size());
        out.stateBytes     = std::as_bytes(std::span{src.states});
        PopulateDecodedRenderers(src.renderers, out.renderers);
        --cpuRemaining;
        return true;
    }

    bool ParticleRenderPayloadReader::NextGpu(DecodedGpuEmitterRecord &out)
    {
        if (!snapshot || cpuRemaining != 0u || gpuRemaining == 0u || gpuCursor >= snapshot->gpuEntries.size())
            return false;
        const auto &src       = snapshot->gpuEntries[gpuCursor++];
        out                   = {};
        out.instanceId        = src.instanceId;
        out.worldRevision     = src.worldRevision;
        out.programHash       = src.programHash;
        out.resetRequested    = src.resetRequested;
        out.simulateThisFrame = src.simulateThisFrame;
        out.warmupSubsteps    = src.warmupSubsteps;
        out.warmupSubDt       = src.warmupSubDt;
        out.frameHeader       = src.frameHeader;
        out.dynamicArenaBytes = std::as_bytes(std::span{src.dynamicArena});
        if (src.program) {
            const auto &prog            = *src.program;
            out.program.present         = true;
            out.program.capacity        = prog.capacity;
            out.program.subUvColumns    = std::max(1u, prog.subUvColumns);
            out.program.subUvRows       = std::max(1u, prog.subUvRows);
            out.program.lutWidth        = prog.lutAtlas.width;
            out.program.lutRowCount     = prog.lutAtlas.rowCount;
            out.program.opStreamBytes   = std::as_bytes(std::span{prog.opStream});
            out.program.paramArenaBytes = std::as_bytes(std::span{prog.paramArena});
            out.program.lutTexelBytes   = std::as_bytes(std::span{prog.lutAtlas.texels});
        }
        out.incomingSubEmitters.reserve(src.incomingSubEmitters.size());
        for (const auto &link : src.incomingSubEmitters) {
            out.incomingSubEmitters.push_back({link.sourceInstanceId, link.header, std::as_bytes(std::span{link.cpuEvents})});
        }
        PopulateDecodedRenderers(src.renderers, out.renderers);
        --gpuRemaining;
        return true;
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload> EncodeParticleRenderFrame(const ParticleRenderFrame             &frame,
                                                                                                 aurora::ViewportId                     output,
                                                                                                 std::span<const ParticleRenderTexture> textures,
                                                                                                 const Uuid                            &view,
                                                                                                 std::span<const ParticleRenderMesh>    meshes)
    {
        return EncodeParticleRenderSnapshot(frame, output, textures, view, meshes);
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeParticleRenderSnapshot(ParticleRenderFrame                    frame,
                                 aurora::ViewportId                     output,
                                 std::span<const ParticleRenderTexture> textures,
                                 const Uuid                            &view,
                                 std::span<const ParticleRenderMesh>    meshes)
    {
        aurora::FrameExtensionPayload payload;
        payload.feature = Name("particle");
        payload.outputs.push_back(output);

        auto snapshot           = std::make_shared<ParticleFrameSnapshot>();
        snapshot->worldRevision = frame.revision;

        const auto resolveTextureIndex = [&](const Uuid &texId, uint32_t &outIdx) -> bool {
            const auto it = std::find_if(textures.begin(), textures.end(), [&](const auto &t) { return t.id == texId; });
            if (it == textures.end())
                return false;
            const auto resIt = std::find(payload.resources.begin(), payload.resources.end(), it->resource);
            outIdx           = static_cast<uint32_t>(resIt - payload.resources.begin());
            if (resIt == payload.resources.end())
                payload.resources.push_back(it->resource);
            return true;
        };

        const auto resolveMeshVertices = [&](const Uuid &meshId) -> std::shared_ptr<const std::vector<Vector4>> {
            if (!meshId)
                return {};
            const auto it = std::find_if(meshes.begin(), meshes.end(), [&](const auto &m) { return m.id == meshId; });
            if (it == meshes.end() || !it->vertices || it->vertices->empty() || (it->vertices->size() % 6u) != 0u ||
                it->vertices->size() > MAX_MESH_VEC4_COUNT)
                return {};
            return it->vertices;
        };

        const auto buildRenderers = [&](std::vector<CompiledRenderer> &src, std::vector<ParticleFrameSnapshot::RendererEntry> &out) {
            out.clear();
            uint32_t outIndex = 0u;
            for (auto &r : src) {
                if (r.type != ParticleRendererType::SPRITE && r.type != ParticleRendererType::RIBBON && r.type != ParticleRendererType::MESH)
                    continue;
                uint32_t texIdx = UINT32_MAX;
                if (!resolveTextureIndex(r.texture, texIdx)) {
                    if (r.type != ParticleRendererType::MESH || !resolveTextureIndex(Uuid{}, texIdx))
                        continue;
                }
                ParticleFrameSnapshot::RendererEntry entry;
                entry.rendererIndex        = outIndex++;
                entry.type                 = r.type;
                entry.blend                = r.blend;
                entry.textureResourceIndex = texIdx;
                entry.paramBlock           = std::move(r.paramBlock);
                if (r.type == ParticleRendererType::MESH && r.mesh) {
                    entry.meshVertices = resolveMeshVertices(r.mesh);
                }
                out.push_back(std::move(entry));
            }
        };

        snapshot->cpuEntries.reserve(frame.cpuFrames.size());
        for (auto &cpu : frame.cpuFrames) {
            if ((cpu.view && cpu.view != view) || cpu.states.empty())
                continue;
            std::vector<ParticleFrameSnapshot::RendererEntry> renderers;
            buildRenderers(cpu.renderers, renderers);
            if (renderers.empty())
                continue;
            ParticleFrameSnapshot::CpuEntry entry;
            entry.instanceId     = cpu.instanceId;
            entry.simSpace       = cpu.simSpace;
            entry.subUvColumns   = std::max(1u, cpu.subUvColumns);
            entry.subUvRows      = std::max(1u, cpu.subUvRows);
            entry.elapsedTime    = cpu.elapsedTime;
            entry.emitterToWorld = cpu.emitterToWorld;
            entry.states         = std::move(cpu.states);
            entry.renderers      = std::move(renderers);
            snapshot->cpuEntries.push_back(std::move(entry));
        }

        snapshot->gpuEntries.reserve(frame.gpuFrames.size());
        for (auto &gpu : frame.gpuFrames) {
            if ((gpu.view && gpu.view != view) || !gpu.instanceId || gpu.frameHeader.capacity == 0u)
                continue;
            std::vector<ParticleFrameSnapshot::RendererEntry> renderers;
            buildRenderers(gpu.renderers, renderers);
            if (renderers.empty() && gpu.frameHeader.eventTriggerMask == 0u)
                continue;
            ParticleFrameSnapshot::GpuEntry entry;
            entry.instanceId        = gpu.instanceId;
            entry.worldRevision     = gpu.worldRevision;
            entry.programHash       = gpu.programHash;
            entry.resetRequested    = gpu.resetRequested;
            entry.simulateThisFrame = gpu.simulateThisFrame;
            entry.warmupSubsteps    = gpu.warmupSubsteps;
            entry.warmupSubDt       = gpu.warmupSubDt;
            entry.frameHeader       = gpu.frameHeader;
            entry.dynamicArena      = std::move(gpu.dynamicArena);
            entry.program           = std::move(gpu.program);
            const size_t subCount   = std::min<size_t>(gpu.incomingSubEmitters.size(), MAX_PARTICLE_SUB_EMITTERS * 4u);
            entry.incomingSubEmitters.reserve(subCount);
            for (size_t s = 0u; s < subCount; ++s) {
                auto &link = gpu.incomingSubEmitters[s];
                ParticleFrameSnapshot::GpuSubEmitterEntry se;
                se.sourceInstanceId = link.sourceInstanceId;
                se.header           = link.rule;
                if (link.cpuEvents.size() > MAX_PARTICLE_EVENTS_PER_FRAME)
                    link.cpuEvents.resize(MAX_PARTICLE_EVENTS_PER_FRAME);
                se.cpuEvents = std::move(link.cpuEvents);
                entry.incomingSubEmitters.push_back(std::move(se));
            }
            entry.renderers = std::move(renderers);
            snapshot->gpuEntries.push_back(std::move(entry));
        }

        payload.snapshot = std::move(snapshot);
#if defined(SKY_DEVELOP) && SKY_DEVELOP
        constexpr bool validateValues = true;
#else
        constexpr bool validateValues = false;
#endif
        if (const auto error = ValidateParticleRenderPayload(payload, validateValues))
            return *error;
        return payload;
    }

} // namespace sky::particle
