#pragma once

#include <core/util/Uuid.h>
#include <framework/asset/AssetRef.h>
#include <particle/ParticleOps.h>

#include <cstdint>
#include <variant>
#include <vector>

namespace sky::particle {

    struct SpriteRendererConfig {
        ParticleSpriteAlignment         alignment        = ParticleSpriteAlignment::CAMERA_FACING;
        ParticleBlendMode               blend            = ParticleBlendMode::ALPHA;
        TaggedAssetRef<"AuroraTexture"> texture;
        Vector2                         pivotOffset{0.f, 0.f};
        Vector3                         facingAxis{0.f, 1.f, 0.f};
        float                           velocityStretch  = 0.f;
        float                           stretchMinLength = 0.f;
        float                           stretchMaxLength = 0.f;
        float                           emissiveScale    = 1.f;
        bool                            softParticles    = false;
        float                           softFadeDistance = 0.5f;
    };

    struct RibbonRendererConfig {
        ParticleBlendMode               blend              = ParticleBlendMode::ALPHA;
        TaggedAssetRef<"AuroraTexture"> texture;
        float                           width              = 0.1f;
        uint32_t                        tessellation       = 1u;
        bool                            faceCamera         = true;
        ParticleRibbonUvMode            uvMode             = ParticleRibbonUvMode::STRETCH;
        float                           uvTileLength       = 1.f;
        float                           uvScrollSpeed      = 0.f;
        float                           widthTaper         = 0.85f;
        float                           alphaTaper         = 1.45f;
        float                           minSegmentDistance = 0.005f;
        float                           emissiveScale      = 1.f;
    };

    struct MeshRendererConfig {
        ParticleMeshPrimitive           primitive     = ParticleMeshPrimitive::CUBE;
        TaggedAssetRef<"AuroraMesh">    mesh;
        TaggedAssetRef<"AuroraTexture"> texture;
        ParticleBlendMode               blend         = ParticleBlendMode::ALPHA;
        Vector3                         meshScale{1.f, 1.f, 1.f};
        float                           emissiveScale = 1.f;
        bool                            velocityAlign = false;
        bool                            doubleSided   = false;
    };

    using ParticleRendererPayload = std::variant<SpriteRendererConfig, RibbonRendererConfig, MeshRendererConfig>;

    static_assert(std::variant_size_v<ParticleRendererPayload> == static_cast<size_t>(ParticleRendererType::END));

    constexpr ParticleRendererType GetRendererType(const ParticleRendererPayload &payload) noexcept
    {
        return static_cast<ParticleRendererType>(payload.index());
    }

    struct ParticleRendererNode {
        Name                    name;
        bool                    enabled = true;
        ParticleRendererPayload payload;
    };

    struct ParticleSubEmitterRule {
        Name                 targetEmitter;
        ParticleEventTrigger trigger          = ParticleEventTrigger::ON_DEATH;
        uint32_t             spawnCount       = 8u;
        float                probability      = 1.f;
        float                inheritVelocity  = 0.35f;
        bool                 inheritColor     = true;
        float                inheritSizeScale = 0.5f;
    };

    // Decoupled WorldSignal emission rule attached to a particle emitter (zero Audio/Animation coupling).
    struct ParticleEmitterSignalRule {
        Name                      tag;
        ParticleSignalTrigger     trigger            = ParticleSignalTrigger::ON_EMITTER_START;
        ParticleSignalAggregation aggregation        = ParticleSignalAggregation::CENTROID;
        float                     minIntervalSeconds = 0.05f;
        uint32_t                  maxSignalsPerFrame = 2u;
        float                     intensityScale     = 1.f;
        uint32_t                  referenceCount     = 8u;
        std::string               payloadJson;
    };

    struct ParticleEmitterDesc {
        Name                                   name;
        bool                                   enabled   = true;
        ParticleSimTarget                      simTarget = ParticleSimTarget::CPU;
        ParticleSimSpace                       simSpace  = ParticleSimSpace::WORLD;
        uint32_t                               capacity  = 256u;
        std::vector<ParticleStageOpNode>       emitterInit;
        std::vector<ParticleStageOpNode>       emitterUpdate;
        std::vector<ParticleStageOpNode>       particleSpawn;
        std::vector<ParticleStageOpNode>       solverUpdate;
        std::vector<ParticleRendererNode>      renderers;
        std::vector<ParticleSubEmitterRule>    subEmitters;
        std::vector<ParticleEmitterSignalRule> signals;
    };

    struct ParticleSystemDesc {
        uint32_t                           schemaVersion = 1u;
        ParticleSystemSettings             settings;
        std::vector<ParticleUserParamDesc> userParameters;
        std::vector<ParticleEmitterDesc>   emitters;
    };

    ParticleEmitterDesc MakeParticleEmitterPreset(ParticlePresetKind preset, Name emitterName = {});

} // namespace sky::particle
