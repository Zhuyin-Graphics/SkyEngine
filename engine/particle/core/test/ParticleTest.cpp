#include <gtest/gtest.h>

#include <particle/ParticleCompiled.h>
#include <particle/ParticleKernels.h>
#include <particle/ParticlePool.h>

#include <cmath>
#include <limits>
#include <string>

using namespace sky;
using namespace sky::particle;

TEST(ParticleCoreTest, StateAndGpuLayoutsAreCrossPlatform16ByteAligned)
{
    EXPECT_EQ(sizeof(ParticleState), 96u);
    EXPECT_EQ(alignof(ParticleState), 16u);
    EXPECT_EQ(sizeof(GpuStageOp), 16u);
    EXPECT_EQ(sizeof(GpuEmitterFrameHeader), 224u);
    EXPECT_EQ(sizeof(GpuEmitterCounterBlock), 64u);

    const Color    c{0.25f, 0.5f, 0.75f, 1.f};
    const uint32_t packed   = PackRgba8(c);
    const Color    unpacked = UnpackRgba8(packed);
    EXPECT_NEAR(unpacked.r, c.r, 1.f / 255.f);
    EXPECT_NEAR(unpacked.g, c.g, 1.f / 255.f);
    EXPECT_NEAR(unpacked.b, c.b, 1.f / 255.f);
    EXPECT_NEAR(unpacked.a, c.a, 1.f / 255.f);
}

TEST(ParticleCoreTest, CurvesLutAtlasValidationAndCompiledHashingWorkWithoutFramework)
{
    curve::Curve curve = MakeScalarCurve({{0.f, 0.f}, {0.5f, 2.f}, {1.f, 4.f}});
    std::string  error;
    EXPECT_TRUE(ValidateParticleCurve(curve, 1u, false, error)) << error;
    EXPECT_FLOAT_EQ(EvaluateScalarCurve(curve, 0.25f), 1.f);
    EXPECT_FLOAT_EQ(EvaluateScalarCurve(curve, 0.75f), 3.f);

    curve::Curve cubic = MakeScalarCurve({{0.f, 0.f}, {1.f, 1.f}}, curve::CurveInterpolation::CUBIC);
    cubic.keys[0].tangentOut.x = 3.f;
    cubic.keys[1].tangentIn.x  = 0.f;
    EXPECT_TRUE(ValidateParticleCurve(cubic, 1u, false, error)) << error;
    EXPECT_GT(EvaluateScalarCurve(cubic, 0.5f), 0.75f);

    curve::Curve colorCurve = MakeColorCurve({{0.f, {1.f, 0.f, 0.f, 1.f}}, {1.f, {0.f, 1.f, 0.f, 0.f}}});
    EXPECT_TRUE(ValidateParticleCurve(colorCurve, 4u, false, error)) << error;
    EXPECT_FALSE(ValidateParticleCurve(colorCurve, 1u, false, error));
    const Color midColor = EvaluateColorCurve(colorCurve, 0.5f);
    EXPECT_NEAR(midColor.r, 0.5f, 1e-4f);
    EXPECT_NEAR(midColor.g, 0.5f, 1e-4f);
    EXPECT_NEAR(midColor.a, 0.5f, 1e-4f);

    ParticleLutAtlas atlas;
    atlas.width    = PARTICLE_LUT_WIDTH;
    atlas.rowCount = 1u;
    atlas.texels.resize(atlas.width, Vector4{0.f, 0.f, 0.f, 0.f});
    for (uint32_t i = 0; i < atlas.width; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(atlas.width - 1u);
        atlas.texels[i] = Vector4{u, 1.f - u, 0.5f, 1.f};
    }
    EXPECT_NEAR(atlas.SampleChannel(0u, 0u, 0.5f), 0.5f, 0.02f);
    EXPECT_NEAR(atlas.SampleChannel(0u, 1u, 0.25f), 0.75f, 0.02f);

    CompiledParticleSystem sys;
    sys.settings.fixedBounds = {{-5.f, -5.f, -5.f}, {5.f, 5.f, 5.f}};
    CompiledEmitterProgram em;
    em.name                      = Name("runtime_only");
    em.capacity                  = 32u;
    em.control.duration          = 2.f;
    em.control.localBounds       = sys.settings.fixedBounds;
    em.control.spawnRateConstant = 20.f;
    em.hash                      = HashCompiledEmitter(em);
    sys.emitters.push_back(em);
    sys.hash = HashCompiledSystem(sys);

    EXPECT_TRUE(ValidateCompiledSystem(sys, error)) << error;
    EXPECT_NE(sys.hash, 0u);

    // Self-loop in sub-emitter graph must be rejected by compiled validation.
    sys.emitters[0].subEmitters.push_back(CompiledSubEmitterRule{0u, ParticleEventTrigger::ON_DEATH, 2u, 1.f, 0.f, true, 1.f});
    EXPECT_FALSE(ValidateCompiledSystem(sys, error));
}

TEST(ParticleCoreTest, PoolAndKernelsStepDirectlyFromCompiledProgram)
{
    CompiledEmitterProgram program;
    program.name                      = Name("direct_sim");
    program.capacity                  = 16u;
    program.control.duration          = 2.f;
    program.control.localBounds       = {{-10.f, -10.f, -10.f}, {10.f, 10.f, 10.f}};
    program.control.spawnRateConstant = 100.f;
    program.control.seedMode          = ParticleSeedMode::FIXED;
    program.control.fixedSeed         = 7u;

    CpuParticlePool pool;
    ASSERT_TRUE(pool.Init(program.capacity));
    EmitterRuntimeState state;
    ParticleKernels::ExecuteEmitterInit(program, 1u, state);

    EmitterFrameInput input;
    input.deltaSeconds = 0.05f;
    EmitterStepOutput step;
    ParticleKernels::ExecuteEmitterUpdate(program, input, pool.aliveCount, state, step);
    EXPECT_TRUE(step.shouldSimulate);
    EXPECT_GT(step.header.spawnCount, 0u);

    ParticleKernels::ExecuteParticleSpawn(program, step.header, step.dynamicArena, pool);
    EXPECT_GT(pool.aliveCount, 0u);

    const uint32_t aliveBefore = pool.aliveCount;
    ParticleKernels::ExecuteSolverUpdate(program, step.header, step.dynamicArena, pool);
    EXPECT_LE(pool.aliveCount, aliveBefore);

    pool.Reset();
    EXPECT_EQ(pool.aliveCount, 0u);
}
