#include <particle/ParticleSystemDesc.h>

namespace sky::particle {
    ParticleEmitterDesc MakeParticleEmitterPreset(ParticlePresetKind preset, Name emitterName)
    {
        ParticleEmitterDesc e;
        e.enabled   = true;
        e.simTarget = ParticleSimTarget::CPU;
        e.simSpace  = ParticleSimSpace::WORLD;
        e.capacity  = 512u;

        const auto pushOp = [](std::vector<ParticleStageOpNode> &stage, const char *name, ParticleOpPayload payload) {
            stage.push_back(ParticleStageOpNode{Name(name), true, std::move(payload)});
        };

        switch (preset) {
        case ParticlePresetKind::CAMPFIRE_FLAME: {
            e.name     = emitterName.GetStr().empty() ? Name("campfire_flame") : emitterName;
            e.simSpace = ParticleSimSpace::LOCAL;
            e.capacity = 256u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{2.f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterInit, "warmup", EmitterWarmupOp{0.5f});
            pushOp(e.emitterUpdate, "spawn_rate", SpawnRateOp{MakeFloatConst(45.f)});
            InitAttributesOp init;
            init.lifetime        = MakeFloatRange(0.45f, 0.85f);
            init.size            = MakeFloatRange(0.35f, 0.65f);
            init.rotation        = MakeFloatRange(-3.14159f, 3.14159f);
            init.angularVelocity = MakeFloatRange(-1.5f, 1.5f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "cone_shape", SpawnShapeConeOp{{0, 0, 0}, {0, 0, 0}, 0.25f, 18.f, 0.f, false});
            pushOp(e.particleSpawn, "rise_vel", InitVelocityLinearOp{MakeVec3Range({-0.25f, 1.4f, -0.25f}, {0.25f, 2.2f, 0.25f})});
            pushOp(e.solverUpdate, "buoyancy", GravityForceOp{MakeVec3Const({0.f, 1.2f, 0.f}), MakeFloatConst(1.f), ParticleSimSpace::LOCAL});
            pushOp(e.solverUpdate, "turbulence", CurlNoiseForceOp{1.8f, MakeFloatConst(0.5f), {0.f, 0.8f, 0.f}, 1u, ParticleSimSpace::LOCAL});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(0.4f), 0.1f, 6.f});
            pushOp(e.solverUpdate, "size_life",
                   SizeOverLifeOp{ParticleModifierMode::MULTIPLY_INITIAL, MakeScalarCurve({{0.f, 0.6f}, {0.3f, 1.15f}, {1.f, 0.15f}})});
            pushOp(e.solverUpdate, "color_life",
                   ColorOverLifeOp{ParticleModifierMode::MULTIPLY_INITIAL,
                                   MakeColorCurve({{0.f, {1.f, 0.95f, 0.75f, 0.f}},
                                                   {0.15f, {1.f, 0.65f, 0.2f, 0.95f}},
                                                   {0.7f, {0.9f, 0.22f, 0.04f, 0.6f}},
                                                   {1.f, {0.3f, 0.05f, 0.01f, 0.f}}})});
            SpriteRendererConfig r;
            r.blend = ParticleBlendMode::ADDITIVE;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        case ParticlePresetKind::SOFT_SMOKE: {
            e.name     = emitterName.GetStr().empty() ? Name("soft_smoke") : emitterName;
            e.capacity = 256u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{4.f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterUpdate, "spawn_rate", SpawnRateOp{MakeFloatConst(16.f)});
            InitAttributesOp init;
            init.lifetime        = MakeFloatRange(2.2f, 3.8f);
            init.size            = MakeFloatRange(0.4f, 0.75f);
            init.rotation        = MakeFloatRange(-3.14159f, 3.14159f);
            init.angularVelocity = MakeFloatRange(-0.5f, 0.5f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "sphere_shape", SpawnShapeSphereOp{{0.f, 0.4f, 0.f}, 0.3f, 1.f, false, false});
            pushOp(e.particleSpawn, "rise_vel", InitVelocityLinearOp{MakeVec3Range({-0.2f, 0.7f, -0.2f}, {0.2f, 1.3f, 0.2f})});
            pushOp(e.solverUpdate, "buoyancy", GravityForceOp{MakeVec3Const({0.f, 0.25f, 0.f}), MakeFloatConst(1.f), ParticleSimSpace::WORLD});
            pushOp(e.solverUpdate, "curl", CurlNoiseForceOp{0.9f, MakeFloatConst(0.45f), {0.f, 0.35f, 0.f}, 1u, ParticleSimSpace::WORLD});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(0.6f), 0.2f, 4.f});
            pushOp(e.solverUpdate, "size_life",
                   SizeOverLifeOp{ParticleModifierMode::MULTIPLY_INITIAL, MakeScalarCurve({{0.f, 0.6f}, {0.5f, 1.6f}, {1.f, 2.5f}})});
            pushOp(e.solverUpdate, "color_life",
                   ColorOverLifeOp{ParticleModifierMode::OVERRIDE,
                                   MakeColorCurve({{0.f, {0.35f, 0.35f, 0.38f, 0.f}},
                                                   {0.2f, {0.35f, 0.35f, 0.38f, 0.45f}},
                                                   {1.f, {0.2f, 0.2f, 0.22f, 0.f}}})});
            SpriteRendererConfig r;
            r.blend = ParticleBlendMode::ALPHA;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        case ParticlePresetKind::RADIAL_BURST: {
            e.name     = emitterName.GetStr().empty() ? Name("radial_burst") : emitterName;
            e.capacity = 512u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{1.5f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterUpdate, "burst", SpawnBurstOp{0.f, 80u, 100u, 1u, 0.f, 1.f});
            InitAttributesOp init;
            init.lifetime = MakeFloatRange(0.5f, 1.1f);
            init.size     = MakeFloatRange(0.05f, 0.12f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "sphere_shell", SpawnShapeSphereOp{{0.f, 0.f, 0.f}, 0.15f, 0.1f, true, false});
            pushOp(e.particleSpawn, "radial_vel", InitVelocityRadialOp{MakeFloatRange(3.f, 7.f), {0.f, 0.f, 0.f}});
            pushOp(e.solverUpdate, "gravity", GravityForceOp{MakeVec3Const({0.f, -9.81f, 0.f}), MakeFloatConst(1.f), ParticleSimSpace::WORLD});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(1.8f), 0.f, 20.f});
            pushOp(e.solverUpdate, "size_life",
                   SizeOverLifeOp{ParticleModifierMode::MULTIPLY_INITIAL, MakeScalarCurve({{0.f, 1.f}, {1.f, 0.1f}})});
            pushOp(e.solverUpdate, "color_life",
                   ColorOverLifeOp{ParticleModifierMode::OVERRIDE,
                                   MakeColorCurve({{0.f, {1.f, 0.9f, 0.5f, 1.f}}, {0.6f, {1.f, 0.35f, 0.05f, 0.8f}}, {1.f, {0.4f, 0.05f, 0.f, 0.f}}})});
            SpriteRendererConfig r;
            r.alignment       = ParticleSpriteAlignment::VELOCITY_STRETCHED;
            r.blend           = ParticleBlendMode::ADDITIVE;
            r.velocityStretch = 0.08f;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        case ParticlePresetKind::PRECIPITATION: {
            e.name     = emitterName.GetStr().empty() ? Name("precipitation") : emitterName;
            e.capacity = 2048u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{2.f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterUpdate, "spawn_rate", SpawnRateOp{MakeFloatConst(256.f)});
            InitAttributesOp init;
            init.lifetime = MakeFloatRange(1.5f, 2.2f);
            init.size     = MakeFloatConst(0.06f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "box_volume", SpawnShapeBoxOp{{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}, {10.f, 5.f, 10.f}, false});
            pushOp(e.particleSpawn, "fall_vel", InitVelocityLinearOp{MakeVec3Const({0.f, -12.f, 0.f})});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(0.f), 0.f, 0.f});
            SpriteRendererConfig r;
            r.alignment       = ParticleSpriteAlignment::VELOCITY_STRETCHED;
            r.blend           = ParticleBlendMode::ALPHA;
            r.velocityStretch = 0.04f;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        case ParticlePresetKind::VORTEX_SWIRL: {
            e.name     = emitterName.GetStr().empty() ? Name("vortex_swirl") : emitterName;
            e.capacity = 1024u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{3.f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterUpdate, "spawn_rate", SpawnRateOp{MakeFloatConst(80.f)});
            InitAttributesOp init;
            init.lifetime = MakeFloatRange(1.5f, 2.8f);
            init.size     = MakeFloatRange(0.05f, 0.14f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "ring_shape", SpawnShapeRingOp{{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}, 0.6f, 1.2f});
            pushOp(e.particleSpawn, "up_vel", InitVelocityLinearOp{MakeVec3Range({-0.1f, 0.4f, -0.1f}, {0.1f, 0.9f, 0.1f})});
            pushOp(e.solverUpdate, "vortex",
                   VortexForceOp{{0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, 4.f, MakeFloatConst(5.f), MakeFloatConst(1.2f), ParticleSimSpace::LOCAL});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(0.45f), 0.f, 10.f});
            pushOp(e.solverUpdate, "color_life",
                   ColorOverLifeOp{ParticleModifierMode::OVERRIDE,
                                   MakeColorCurve({{0.f, {0.3f, 0.8f, 1.f, 0.f}}, {0.2f, {0.4f, 0.9f, 1.f, 1.f}}, {1.f, {0.1f, 0.3f, 0.9f, 0.f}}})});
            SpriteRendererConfig r;
            r.blend = ParticleBlendMode::ADDITIVE;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        case ParticlePresetKind::SPARKS:
        default: {
            e.name     = emitterName.GetStr().empty() ? Name("sparks") : emitterName;
            e.capacity = 512u;
            pushOp(e.emitterInit, "lifecycle", EmitterLifecycleOp{2.f, 0.f, ParticleLoopMode::INFINITE, 1u});
            pushOp(e.emitterUpdate, "spawn_rate", SpawnRateOp{MakeFloatConst(40.f)});
            InitAttributesOp init;
            init.lifetime = MakeFloatRange(0.8f, 1.8f);
            init.size     = MakeFloatRange(0.04f, 0.1f);
            pushOp(e.particleSpawn, "init_attributes", init);
            pushOp(e.particleSpawn, "sphere_shape", SpawnShapeSphereOp{{0.f, 0.f, 0.f}, 0.2f, 1.f, false, false});
            pushOp(e.particleSpawn, "init_vel", InitVelocityLinearOp{MakeVec3Range({-0.8f, 1.2f, -0.8f}, {0.8f, 2.6f, 0.8f})});
            pushOp(e.solverUpdate, "gravity", GravityForceOp{MakeVec3Const({0.f, -2.5f, 0.f}), MakeFloatConst(1.f), ParticleSimSpace::WORLD});
            pushOp(e.solverUpdate, "solve_motion", SolveForcesOp{MakeFloatConst(0.15f), 0.f, 15.f});
            pushOp(e.solverUpdate, "size_life",
                   SizeOverLifeOp{ParticleModifierMode::MULTIPLY_INITIAL, MakeScalarCurve({{0.f, 0.8f}, {0.4f, 1.1f}, {1.f, 0.15f}})});
            pushOp(e.solverUpdate, "color_life",
                   ColorOverLifeOp{ParticleModifierMode::OVERRIDE,
                                   MakeColorCurve({{0.f, {1.f, 0.85f, 0.45f, 1.f}},
                                                   {0.5f, {1.f, 0.4f, 0.08f, 0.9f}},
                                                   {1.f, {0.4f, 0.05f, 0.f, 0.f}}})});
            SpriteRendererConfig r;
            r.alignment       = ParticleSpriteAlignment::VELOCITY_STRETCHED;
            r.blend           = ParticleBlendMode::ADDITIVE;
            r.velocityStretch = 0.06f;
            e.renderers.push_back(ParticleRendererNode{Name("sprite"), true, r});
            break;
        }
        }
        return e;
    }

} // namespace sky::particle
