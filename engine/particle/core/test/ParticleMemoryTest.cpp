//
// Created on 2026/12/26.
//

#include <core/async/Task.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/memory/ScratchArena.h>
#include <particle/ParticleCompiled.h>
#include <particle/ParticleKernels.h>
#include <particle/ParticleOps.h>
#include <particle/ParticlePool.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace sky;
using namespace sky::particle;

namespace {

    constexpr uint32_t kBirthTriggerBit = 1u << static_cast<uint32_t>(ParticleEventTrigger::ON_BIRTH);
    constexpr uint32_t kDeathTriggerBit = 1u << static_cast<uint32_t>(ParticleEventTrigger::ON_DEATH);

    CompiledEmitterProgram BuildParallelTestProgram(uint32_t capacity, uint32_t eventTriggerMask, float spawnRate = 30000.f)
    {
        CompiledEmitterProgram program;
        program.name                      = Name("particle_memory_test");
        program.capacity                  = capacity;
        program.control.duration          = 10.f;
        program.control.loopMode          = ParticleLoopMode::INFINITE;
        program.control.localBounds       = {{-50.f, -50.f, -50.f}, {50.f, 50.f, 50.f}};
        program.control.spawnRateConstant = spawnRate;
        program.control.seedMode          = ParticleSeedMode::FIXED;
        program.control.fixedSeed         = 1337u;
        program.eventTriggerMask          = eventTriggerMask;

        GpuInitAttributesParams initParams;
        initParams.lifetimeSizeRange = Vector4{0.08f, 0.12f, 0.25f, 0.50f};
        initParams.colorMin          = Vector4{0.2f, 0.4f, 0.8f, 1.f};
        initParams.colorMax          = Vector4{0.4f, 0.6f, 1.0f, 1.f};
        const uint32_t initOffset    = AppendGpuParamBlock(program.paramArena, initParams);
        program.opStream.push_back(GpuStageOp{static_cast<uint32_t>(ParticleOpCode::INIT_ATTRIBUTES), 0u, initOffset, INVALID_PARTICLE_SLOT});
        program.spawnOpOffset = 0u;
        program.spawnOpCount  = 1u;

        GpuVectorForceParams gravParams;
        gravParams.vectorAndStrength = Vector4{0.f, -9.81f, 0.f, 1.f};
        const uint32_t gravOffset    = AppendGpuParamBlock(program.paramArena, gravParams);

        GpuSolveForcesParams solveParams;
        solveParams.dragAndLimits = Vector4{0.05f, 0.f, 100.f, 0.f};
        const uint32_t solveOffset = AppendGpuParamBlock(program.paramArena, solveParams);

        program.solverOpOffset = static_cast<uint32_t>(program.opStream.size());
        program.opStream.push_back(GpuStageOp{static_cast<uint32_t>(ParticleOpCode::FORCE_GRAVITY), 0u, gravOffset, INVALID_PARTICLE_SLOT});
        program.opStream.push_back(
            GpuStageOp{static_cast<uint32_t>(ParticleOpCode::SOLVE_FORCES_AND_VELOCITY), 0u, solveOffset, INVALID_PARTICLE_SLOT});
        program.solverOpCount = 2u;

        return program;
    }

    GpuEmitterFrameHeader MakeSolverHeader(const CompiledEmitterProgram &program, float dt, uint32_t maxEventsOut)
    {
        GpuEmitterFrameHeader header;
        header.emitterToWorld    = Matrix4::Identity();
        header.worldToEmitter    = Matrix4::Identity();
        header.emitterVelocityDt = Vector4{0.f, 0.f, 0.f, dt};
        header.timing            = Vector4{0.25f, 1.0f, 0.f, 0.f};
        header.spawnOpOffset     = program.spawnOpOffset;
        header.spawnOpCount      = program.spawnOpCount;
        header.solverOpOffset    = program.solverOpOffset;
        header.solverOpCount     = program.solverOpCount;
        header.capacity          = program.capacity;
        header.simSpace          = static_cast<uint32_t>(program.simSpace);
        header.eventTriggerMask  = program.eventTriggerMask;
        header.maxEventsOut      = maxEventsOut;
        return header;
    }

    void PopulatePoolWithDyingSubset(CpuParticlePool &pool,
                                     uint32_t         totalCount,
                                     uint32_t         deathStride,
                                     uint32_t         seedBase,
                                     std::vector<uint32_t> &outExpectedDeadSeeds)
    {
        ASSERT_TRUE(pool.Init(totalCount));
        outExpectedDeadSeeds.clear();

        for (uint32_t i = 0; i < totalCount; ++i) {
            uint32_t slot = INVALID_PARTICLE_SLOT;
            ASSERT_TRUE(pool.AllocateSlot(slot));

            ParticleState st;
            st.position           = Vector3{static_cast<float>(i) * 0.125f, 2.0f, -static_cast<float>(i % 64u) * 0.25f};
            st.velocity           = Vector3{1.0f, 2.0f, -0.5f};
            st.color              = Color{0.25f, 0.5f, 0.75f, 1.0f};
            st.size               = 0.25f + static_cast<float>(i % 16u) * 0.05f;
            st.initialSize        = Vector2{st.size, st.size};
            st.invMass            = 1.0f;
            st.seed               = seedBase + i;
            st.initialColorPacked = PackRgba8(st.color);

            const bool willDie = (deathStride > 0u) && ((i % deathStride) == 0u);
            st.age             = willDie ? 0.95f : 0.10f;
            st.lifetime        = willDie ? 1.00f : 10.0f;

            pool.WriteSlot(slot, st);
            if (willDie) {
                outExpectedDeadSeeds.push_back(st.seed);
            }
        }
    }

    bool VerifyEventIntegrity(const GpuParticleEvent &ev, uint32_t expectedSeed, ParticleEventTrigger expectedTrigger) noexcept
    {
        return ev.seed == expectedSeed && ev.trigger == static_cast<uint32_t>(expectedTrigger) && std::isfinite(ev.positionSize.x) &&
               std::isfinite(ev.positionSize.y) && std::isfinite(ev.positionSize.z) && ev.positionSize.w > 0.f &&
               std::isfinite(ev.velocityAge.x) && std::isfinite(ev.velocityAge.y) && std::isfinite(ev.velocityAge.z) &&
               std::isfinite(ev.velocityAge.w);
    }

} // namespace

TEST(ParticleMemoryTest, ParallelSolverUpdateLowEventCountInlineScratchDeterministic)
{
    const uint32_t workers     = (std::max)(1u, TaskExecutor::Get()->GetPool().GetThreadCount());
    const uint32_t count       = (std::max)(2048u, workers * 256u);
    const uint32_t deathStride = (std::max)(32u, count / (workers * 8u));

    const CompiledEmitterProgram program = BuildParallelTestProgram(count, kDeathTriggerBit);
    const GpuEmitterFrameHeader  header  = MakeSolverHeader(program, 0.1f, 4096u);

    CpuParticlePool       poolA;
    std::vector<uint32_t> expectedDeadSeeds;
    PopulatePoolWithDyingSubset(poolA, count, deathStride, 10000u, expectedDeadSeeds);
    ASSERT_GE(expectedDeadSeeds.size(), 8u);
    // Keep average events/worker well within inline per-worker bucket capacity (<= 32).
    ASSERT_LE(expectedDeadSeeds.size(), static_cast<size_t>(workers) * 16u);

    std::vector<GpuParticleEvent> eventsA;
    ParticleKernels::ExecuteSolverUpdate(program, header, {}, poolA, &eventsA);

    EXPECT_EQ(poolA.aliveCount, count - static_cast<uint32_t>(expectedDeadSeeds.size()));
    ASSERT_EQ(eventsA.size(), expectedDeadSeeds.size());
    for (size_t i = 0; i < expectedDeadSeeds.size(); ++i) {
        EXPECT_TRUE(VerifyEventIntegrity(eventsA[i], expectedDeadSeeds[i], ParticleEventTrigger::ON_DEATH)) << "index=" << i;
    }

    // Re-running on an identical pool must produce bit-identical events in deterministic worker order.
    CpuParticlePool       poolB;
    std::vector<uint32_t> expectedDeadSeedsB;
    PopulatePoolWithDyingSubset(poolB, count, deathStride, 10000u, expectedDeadSeedsB);

    std::vector<GpuParticleEvent> eventsB;
    ParticleKernels::ExecuteSolverUpdate(program, header, {}, poolB, &eventsB);
    ASSERT_EQ(eventsB.size(), eventsA.size());
    EXPECT_EQ(std::memcmp(eventsA.data(), eventsB.data(), eventsA.size() * sizeof(GpuParticleEvent)), 0);

    const auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
}

TEST(ParticleMemoryTest, ParallelSolverUpdateHighEventCountOverflowAndMaxEventsCap)
{
    const uint32_t workers = (std::max)(1u, TaskExecutor::Get()->GetPool().GetThreadCount());
    // Every worker produces >= 128 death events (> 64/worker), exercising the bucket overflow path.
    const uint32_t count = (std::max)(4096u, workers * 256u);

    const CompiledEmitterProgram program = BuildParallelTestProgram(count, kDeathTriggerBit);

    // Uncapped run 1.
    CpuParticlePool       poolFullA;
    std::vector<uint32_t> expectedDead;
    PopulatePoolWithDyingSubset(poolFullA, count, 1u, 20000u, expectedDead);
    ASSERT_EQ(expectedDead.size(), count);

    const GpuEmitterFrameHeader   fullHeader = MakeSolverHeader(program, 0.1f, count);
    std::vector<GpuParticleEvent> eventsFullA;
    ParticleKernels::ExecuteSolverUpdate(program, fullHeader, {}, poolFullA, &eventsFullA);

    EXPECT_EQ(poolFullA.aliveCount, 0u);
    ASSERT_EQ(eventsFullA.size(), count);
    for (uint32_t i = 0; i < count; ++i) {
        ASSERT_TRUE(VerifyEventIntegrity(eventsFullA[i], expectedDead[i], ParticleEventTrigger::ON_DEATH)) << "index=" << i;
    }

    // Uncapped run 2: verify exact cross-run bit determinism under parallel overflow merging.
    CpuParticlePool       poolFullB;
    std::vector<uint32_t> expectedDeadB;
    PopulatePoolWithDyingSubset(poolFullB, count, 1u, 20000u, expectedDeadB);

    std::vector<GpuParticleEvent> eventsFullB;
    ParticleKernels::ExecuteSolverUpdate(program, fullHeader, {}, poolFullB, &eventsFullB);
    ASSERT_EQ(eventsFullB.size(), eventsFullA.size());
    EXPECT_EQ(std::memcmp(eventsFullA.data(), eventsFullB.data(), eventsFullA.size() * sizeof(GpuParticleEvent)), 0);

    // Capped run (maxEventsOut = 150) must return the exact deterministic prefix of length 150.
    constexpr uint32_t    kCapMid = 150u;
    CpuParticlePool       poolCapMid;
    std::vector<uint32_t> expectedMid;
    PopulatePoolWithDyingSubset(poolCapMid, count, 1u, 20000u, expectedMid);

    const GpuEmitterFrameHeader   capMidHeader = MakeSolverHeader(program, 0.1f, kCapMid);
    std::vector<GpuParticleEvent> eventsCapMid;
    ParticleKernels::ExecuteSolverUpdate(program, capMidHeader, {}, poolCapMid, &eventsCapMid);
    EXPECT_EQ(poolCapMid.aliveCount, 0u);
    ASSERT_EQ(eventsCapMid.size(), kCapMid);
    EXPECT_EQ(std::memcmp(eventsCapMid.data(), eventsFullA.data(), kCapMid * sizeof(GpuParticleEvent)), 0);

    // Boundary cap (maxEventsOut = 1) must return exactly the first event.
    CpuParticlePool       poolCapOne;
    std::vector<uint32_t> expectedOne;
    PopulatePoolWithDyingSubset(poolCapOne, count, 1u, 20000u, expectedOne);

    const GpuEmitterFrameHeader   capOneHeader = MakeSolverHeader(program, 0.1f, 1u);
    std::vector<GpuParticleEvent> eventsCapOne;
    ParticleKernels::ExecuteSolverUpdate(program, capOneHeader, {}, poolCapOne, &eventsCapOne);
    EXPECT_EQ(poolCapOne.aliveCount, 0u);
    ASSERT_EQ(eventsCapOne.size(), 1u);
    EXPECT_EQ(std::memcmp(eventsCapOne.data(), eventsFullA.data(), sizeof(GpuParticleEvent)), 0);

    const auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
}

TEST(ParticleMemoryTest, ParallelSolverUpdateNullEventsOutRunsCleanly)
{
    const uint32_t               workers = (std::max)(1u, TaskExecutor::Get()->GetPool().GetThreadCount());
    const uint32_t               count   = (std::max)(2048u, workers * 128u);
    const CompiledEmitterProgram program = BuildParallelTestProgram(count, kDeathTriggerBit);
    const GpuEmitterFrameHeader  header  = MakeSolverHeader(program, 0.1f, count);

    for (int round = 0; round < 10; ++round) {
        CpuParticlePool       pool;
        std::vector<uint32_t> expectedDead;
        PopulatePoolWithDyingSubset(pool, count, 2u, 30000u + static_cast<uint32_t>(round) * count, expectedDead);

        ParticleKernels::ExecuteSolverUpdate(program, header, {}, pool, nullptr);

        const uint32_t expectedSurvivors = count - static_cast<uint32_t>(expectedDead.size());
        ASSERT_EQ(pool.aliveCount, expectedSurvivors);
        ASSERT_GT(pool.aliveCount, 0u);

        // Surviving particles must have received downward gravity acceleration.
        const ParticleState sample = pool.ReadSlot(pool.alive[0]);
        EXPECT_LT(sample.velocity.y, 2.0f);

        const auto &ctx = ThreadMemoryContext::Current();
        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }
}

TEST(ParticleMemoryTest, SteadyStateSimulationLoopUnwindsScratchAndBoundsChunks)
{
    constexpr uint32_t           kCapacity = 2048u;
    const CompiledEmitterProgram program   = BuildParallelTestProgram(kCapacity, kDeathTriggerBit, 32000.f);

    CpuParticlePool pool;
    ASSERT_TRUE(pool.Init(kCapacity));

    EmitterRuntimeState state;
    ParticleKernels::ExecuteEmitterInit(program, 42u, state);

    EmitterFrameInput input;
    input.deltaSeconds = 1.f / 60.f;

    EmitterStepOutput step;
    step.dynamicArena.reserve(16u);
    std::vector<GpuParticleEvent> events;
    events.reserve(MAX_PARTICLE_EVENTS_PER_FRAME);

    // Warmup to populate the pool past the parallel solver threshold (>= 1024 alive).
    for (int frame = 0; frame < 25; ++frame) {
        events.clear();
        ParticleKernels::ExecuteEmitterUpdate(program, input, pool.aliveCount, state, step);
        ASSERT_TRUE(step.shouldSimulate);
        if (step.header.maxEventsOut == 0u) {
            step.header.maxEventsOut = MAX_PARTICLE_EVENTS_PER_FRAME;
        }
        ParticleKernels::ExecuteParticleSpawn(program, step.header, step.dynamicArena, pool, &events);
        ParticleKernels::ExecuteSolverUpdate(program, step.header, step.dynamicArena, pool, &events);
    }
    ASSERT_GE(pool.aliveCount, 1024u);

    auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalBefore = MemoryManager::GetGlobalStats(true);
#endif

    for (int frame = 0; frame < 100; ++frame) {
        events.clear();
        ParticleKernels::ExecuteEmitterUpdate(program, input, pool.aliveCount, state, step);
        ASSERT_TRUE(step.shouldSimulate);
        if (step.header.maxEventsOut == 0u) {
            step.header.maxEventsOut = MAX_PARTICLE_EVENTS_PER_FRAME;
        }
        ParticleKernels::ExecuteParticleSpawn(program, step.header, step.dynamicArena, pool, &events);
        ParticleKernels::ExecuteSolverUpdate(program, step.header, step.dynamicArena, pool, &events);

        EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
        EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);
    }

    ThreadMemoryContext::FlushCurrentThread();
    MemoryManager::TickFrame();

#if SKY_USE_CUSTOM_MEMORY
    const SkyMemGlobalStats globalAfter = MemoryManager::GetGlobalStats(true);
    EXPECT_LE(globalAfter.chunkPoolInUseBytes, globalBefore.chunkPoolInUseBytes + 256u * 1024u);
    EXPECT_LE(globalAfter.largeLiveBytes, globalBefore.largeLiveBytes + 256u * 1024u);
#endif
}

TEST(ParticleMemoryTest, CpuWarmupAndParticleTagAttribution)
{
    constexpr uint32_t     kCapacity = 2048u;
    CompiledEmitterProgram warmupProgram = BuildParallelTestProgram(kCapacity, kDeathTriggerBit, 20000.f);
    warmupProgram.control.warmupSeconds  = 0.2f;

    CpuParticlePool     warmupPool;
    EmitterRuntimeState warmupState;
    ASSERT_TRUE(warmupPool.Init(kCapacity));
    ParticleKernels::ExecuteEmitterInit(warmupProgram, 99u, warmupState);

    EmitterFrameInput warmupInput;
    warmupInput.deltaSeconds = 1.f / 60.f;
    ParticleKernels::ExecuteCpuWarmup(warmupProgram, warmupInput, warmupState, warmupPool);
    EXPECT_GT(warmupPool.aliveCount, 0u);

    const auto &ctx = ThreadMemoryContext::Current();
    EXPECT_EQ(ctx.scratchBanks[0].GetUsedBytes(), 0u);
    EXPECT_EQ(ctx.scratchBanks[1].GetUsedBytes(), 0u);

#if SKY_USE_CUSTOM_MEMORY && SKY_MEMORY_TRACKING && defined(SKY_OVERRIDE_GLOBAL_NEW) && SKY_OVERRIDE_GLOBAL_NEW && !SKY_HAS_ASAN
    // Verify ExecuteSolverUpdate allocates eventsOut under SKY_MEM_TAG_SCOPE(MemoryTag::Particle).
    {
        const CompiledEmitterProgram solverProgram = BuildParallelTestProgram(kCapacity, kDeathTriggerBit);
        CpuParticlePool              solverPool;
        std::vector<uint32_t>        expectedDead;
        PopulatePoolWithDyingSubset(solverPool, kCapacity, 1u, 50000u, expectedDead);

        ThreadMemoryContext::FlushCurrentThread();
        MemoryManager::TickFrame();
        SkyMemBucketStats partBefore{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partBefore));

        {
            const GpuEmitterFrameHeader   header = MakeSolverHeader(solverProgram, 0.1f, kCapacity);
            std::vector<GpuParticleEvent> freshEvents;
            ParticleKernels::ExecuteSolverUpdate(solverProgram, header, {}, solverPool, &freshEvents);
            ASSERT_EQ(freshEvents.size(), kCapacity);

            MemoryManager::TickFrame();
            SkyMemBucketStats partDuring{};
            ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partDuring));
            EXPECT_GE(partDuring.liveBytes, partBefore.liveBytes + freshEvents.size() * sizeof(GpuParticleEvent));
            EXPECT_GT(partDuring.allocCount, partBefore.allocCount);
        }

        ThreadMemoryContext::FlushCurrentThread();
        MemoryManager::TickFrame();
        SkyMemBucketStats partAfter{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partAfter));
        EXPECT_EQ(partAfter.liveBytes, partBefore.liveBytes);
    }

    // Verify ExecuteParticleSpawn allocates ON_BIRTH eventsOut under SKY_MEM_TAG_SCOPE(MemoryTag::Particle).
    {
        const CompiledEmitterProgram spawnProgram = BuildParallelTestProgram(kCapacity, kBirthTriggerBit);
        CpuParticlePool              spawnPool;
        ASSERT_TRUE(spawnPool.Init(kCapacity));

        ThreadMemoryContext::FlushCurrentThread();
        MemoryManager::TickFrame();
        SkyMemBucketStats partBefore{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partBefore));

        {
            GpuEmitterFrameHeader header = MakeSolverHeader(spawnProgram, 1.f / 60.f, kCapacity);
            header.spawnCount            = kCapacity;
            std::vector<GpuParticleEvent> birthEvents;
            ParticleKernels::ExecuteParticleSpawn(spawnProgram, header, {}, spawnPool, &birthEvents);
            ASSERT_EQ(birthEvents.size(), kCapacity);

            MemoryManager::TickFrame();
            SkyMemBucketStats partDuring{};
            ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partDuring));
            EXPECT_GE(partDuring.liveBytes, partBefore.liveBytes + birthEvents.size() * sizeof(GpuParticleEvent));
            EXPECT_GT(partDuring.allocCount, partBefore.allocCount);
        }

        ThreadMemoryContext::FlushCurrentThread();
        MemoryManager::TickFrame();
        SkyMemBucketStats partAfter{};
        ASSERT_TRUE(MemoryManager::GetTagStats(MemoryTag::Particle, partAfter));
        EXPECT_EQ(partAfter.liveBytes, partBefore.liveBytes);
    }
#endif
}
