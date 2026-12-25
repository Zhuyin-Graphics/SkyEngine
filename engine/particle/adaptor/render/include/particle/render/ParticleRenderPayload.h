#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/ISceneExtensionSnapshot.h>
#include <core/util/Uuid.h>
#include <particle/ParticleGpuLayout.h>
#include <particle/ParticleRenderTypes.h>
#include <particle/render/IParticleRendererBackend.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace sky::particle {

    struct ParticleRenderTexture {
        Uuid                      id;
        aurora::RenderResourceKey resource;
    };

    struct ParticleRenderMesh {
        Uuid                                       id;
        std::shared_ptr<const std::vector<Vector4>> vertices; // Non-indexed triangles: 2 float4s per vertex ({pos.xyz, u}, {normal.xyz, v})
    };

    struct DecodedCpuEmitterRecord {
        Uuid                                 instanceId;
        ParticleSimSpace                     simSpace       = ParticleSimSpace::WORLD;
        uint32_t                             subUvColumns   = 1u;
        uint32_t                             subUvRows      = 1u;
        float                                elapsedTime    = 0.f;
        Matrix4                              emitterToWorld = Matrix4::Identity();
        uint32_t                             stateCount     = 0u;
        std::span<const std::byte>           stateBytes;
        std::vector<ParticleDecodedRenderer> renderers;
    };

    struct DecodedGpuSubEmitterLink {
        Uuid                       sourceInstanceId; // Empty for CPU->GPU event list
        GpuSubEmitterSpawnHeader   header;
        std::span<const std::byte> cpuEventBytes;    // N * sizeof(GpuParticleEvent) when sourceInstanceId is empty
    };

    struct DecodedGpuProgramSlice {
        bool                       present      = false;
        uint32_t                   capacity     = 0u;
        uint32_t                   subUvColumns = 1u;
        uint32_t                   subUvRows    = 1u;
        uint32_t                   lutWidth     = PARTICLE_LUT_WIDTH;
        uint32_t                   lutRowCount  = 0u;
        std::span<const std::byte> opStreamBytes;
        std::span<const std::byte> paramArenaBytes;
        std::span<const std::byte> lutTexelBytes;
    };

    struct DecodedGpuEmitterRecord {
        Uuid                                  instanceId;
        uint64_t                              worldRevision     = 0u;
        uint64_t                              programHash       = 0u;
        bool                                  resetRequested    = false;
        bool                                  simulateThisFrame = true;
        uint32_t                              warmupSubsteps    = 0u;
        float                                 warmupSubDt       = 0.f;
        GpuEmitterFrameHeader                 frameHeader;
        std::span<const std::byte>            dynamicArenaBytes;
        DecodedGpuProgramSlice                program;
        std::vector<DecodedGpuSubEmitterLink> incomingSubEmitters;
        std::vector<ParticleDecodedRenderer>  renderers;
    };

    constexpr aurora::SceneExtensionTypeId PARTICLE_FRAME_SNAPSHOT_TYPE =
        aurora::MakeSceneExtensionTypeId("sky::particle::ParticleFrameSnapshot");

    // Immutable zero-copy per-frame particle snapshot carried on FrameExtensionPayload::snapshot.
    struct ParticleFrameSnapshot final : aurora::SceneExtensionSnapshot<ParticleFrameSnapshot, PARTICLE_FRAME_SNAPSHOT_TYPE> {
        struct RendererEntry {
            uint32_t                                   rendererIndex        = 0u;
            ParticleRendererType                       type                 = ParticleRendererType::SPRITE;
            ParticleBlendMode                          blend                = ParticleBlendMode::ALPHA;
            uint32_t                                   textureResourceIndex = UINT32_MAX;
            std::vector<Vector4>                       paramBlock;
            std::shared_ptr<const std::vector<Vector4>> meshVertices;
        };
        struct CpuEntry {
            Uuid                       instanceId;
            ParticleSimSpace           simSpace       = ParticleSimSpace::WORLD;
            uint32_t                   subUvColumns   = 1u;
            uint32_t                   subUvRows      = 1u;
            float                      elapsedTime    = 0.f;
            Matrix4                    emitterToWorld = Matrix4::Identity();
            std::vector<ParticleState> states;
            std::vector<RendererEntry> renderers;
        };
        struct GpuSubEmitterEntry {
            Uuid                          sourceInstanceId;
            GpuSubEmitterSpawnHeader      header;
            std::vector<GpuParticleEvent> cpuEvents;
        };
        struct GpuEntry {
            Uuid                                    instanceId;
            uint64_t                                worldRevision     = 0u;
            uint64_t                                programHash       = 0u;
            bool                                    resetRequested    = false;
            bool                                    simulateThisFrame = true;
            uint32_t                                warmupSubsteps    = 0u;
            float                                   warmupSubDt       = 0.f;
            GpuEmitterFrameHeader                   frameHeader;
            std::vector<Vector4>                    dynamicArena;
            std::shared_ptr<const CompiledEmitterProgram> program;
            std::vector<GpuSubEmitterEntry>         incomingSubEmitters;
            std::vector<RendererEntry>              renderers;
        };

        uint64_t              worldRevision = 0u;
        std::vector<CpuEntry> cpuEntries;
        std::vector<GpuEntry> gpuEntries;
    };

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeParticleRenderFrame(const ParticleRenderFrame &,
                              aurora::ViewportId,
                              std::span<const ParticleRenderTexture>,
                              const Uuid                         &view   = {},
                              std::span<const ParticleRenderMesh> meshes = {});

    // Zero-copy typed snapshot encoder used by live runtime render sources.
    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeParticleRenderSnapshot(ParticleRenderFrame,
                                 aurora::ViewportId,
                                 std::span<const ParticleRenderTexture>,
                                 const Uuid                         &view   = {},
                                 std::span<const ParticleRenderMesh> meshes = {});

    std::optional<aurora::RendererError> ValidateParticleRenderPayload(const aurora::FrameExtensionPayload &, bool validateValues = false);

    // Reads either a typed ParticleFrameSnapshot or binary wire bytes already validated by ValidateParticleRenderPayload.
    class ParticleRenderPayloadReader {
    public:
        explicit ParticleRenderPayloadReader(std::span<const std::byte> bytes);
        explicit ParticleRenderPayloadReader(const aurora::FrameExtensionPayload &payload);

        uint64_t WorldRevision() const noexcept { return worldRevision; }
        uint32_t CpuCount() const noexcept { return cpuRemaining; }
        uint32_t GpuCount() const noexcept { return gpuRemaining; }

        bool NextCpu(DecodedCpuEmitterRecord &out);
        bool NextGpu(DecodedGpuEmitterRecord &out);

    private:
        const ParticleFrameSnapshot *snapshot      = nullptr;
        size_t                       cpuCursor     = 0u;
        size_t                       gpuCursor     = 0u;
        std::span<const std::byte>   bytes;
        size_t                       offset        = 0u;
        uint64_t                     worldRevision = 0u;
        uint32_t                     cpuRemaining  = 0u;
        uint32_t                     gpuRemaining  = 0u;
    };

} // namespace sky::particle
