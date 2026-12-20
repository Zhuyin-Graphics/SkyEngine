//
// Created on 2026/12/19.
//

#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <vector>

using namespace sky;

namespace {

    class RecordingSignalListener final : public IWorldSignalListener {
    public:
        void OnWorldSignal(const WorldSignal &signal) override
        {
            received.push_back(signal);
            if (onSignal) {
                onSignal(signal);
            }
        }

        std::vector<WorldSignal>                received;
        std::function<void(const WorldSignal &)> onSignal;
    };

    class PhasedSubSystem final : public IWorldSubSystem {
    public:
        PhasedSubSystem(std::string inLabel, WorldSubSystemPhase inPhase, int32_t inOrder, std::vector<std::string> &inLog)
            : label(std::move(inLabel)), phase(inPhase), order(inOrder), log(inLog)
        {
        }

        WorldSubSystemPhase GetTickPhase() const noexcept override
        {
            return phase;
        }
        int32_t GetTickOrder() const noexcept override
        {
            return order;
        }
        void PreTick(float) override
        {
            log.push_back("Pre:" + label);
        }
        void Tick(float) override
        {
            log.push_back("Tick:" + label);
        }
        void PostTick(float) override
        {
            log.push_back("Post:" + label);
        }

    private:
        std::string               label;
        WorldSubSystemPhase       phase;
        int32_t                   order;
        std::vector<std::string> &log;
    };

} // namespace

TEST(WorldSignalTest, DispatchesScopedToTargetWorld)
{
    WorldPtr worldA = World::CreateWorld();
    WorldPtr worldB = World::CreateWorld();

    RecordingSignalListener                 listenerA;
    RecordingSignalListener                 listenerB;
    EventBinder<IWorldSignalListener>       binderA;
    EventBinder<IWorldSignalListener>       binderB;
    binderA.Bind(&listenerA, worldA.Get());
    binderB.Bind(&listenerB, worldB.Get());

    WorldSignal sig;
    sig.actor        = Uuid::Create();
    sig.sourceSystem = Name("Animation");
    sig.tag          = Name("sfx.footstep.left");
    sig.phase        = WorldSignalPhase::Instant;
    sig.intensity    = 0.75f;
    sig.worldTransform.translation = Vector3{1.f, 2.f, 3.f};

    EXPECT_TRUE(worldA->DispatchSignal(sig));
    ASSERT_EQ(listenerA.received.size(), 1u);
    EXPECT_TRUE(listenerB.received.empty());
    EXPECT_EQ(listenerA.received[0].world, worldA.Get());
    EXPECT_EQ(listenerA.received[0].actor, sig.actor);
    EXPECT_EQ(listenerA.received[0].tag, Name("sfx.footstep.left"));
    EXPECT_EQ(listenerA.received[0].depth, 0u);
    EXPECT_FLOAT_EQ(listenerA.received[0].intensity, 0.75f);
}

TEST(WorldSignalTest, EnforcesReentrancyDepthLimit)
{
    WorldPtr world = World::CreateWorld();

    RecordingSignalListener           listener;
    EventBinder<IWorldSignalListener> binder;
    uint32_t                          rejectedCount = 0u;
    listener.onSignal = [&](const WorldSignal &incoming) {
        WorldSignal next = incoming;
        next.tag         = Name("chain.step");
        if (!world->DispatchSignal(next)) {
            ++rejectedCount;
        }
    };
    binder.Bind(&listener, world.Get());

    WorldSignal root;
    root.tag = Name("chain.root");
    EXPECT_TRUE(world->DispatchSignal(root));

    ASSERT_EQ(listener.received.size(), MAX_WORLD_SIGNAL_DEPTH);
    for (uint32_t i = 0u; i < MAX_WORLD_SIGNAL_DEPTH; ++i) {
        EXPECT_EQ(listener.received[i].depth, i);
    }
    EXPECT_EQ(rejectedCount, 1u);

    // Depth resets cleanly after outer dispatch finishes.
    listener.onSignal = nullptr;
    listener.received.clear();
    EXPECT_TRUE(world->DispatchSignal(root));
    ASSERT_EQ(listener.received.size(), 1u);
    EXPECT_EQ(listener.received[0].depth, 0u);
}

TEST(WorldSignalTest, SubSystemsTickInDeterministicPhaseAndOrder)
{
    WorldPtr                 world = World::CreateWorld();
    std::vector<std::string> log;

    // Attach in intentionally scrambled order.
    world->AddSubSystem(Name("Audio"), new PhasedSubSystem("Audio", WorldSubSystemPhase::Presentation, 0, log));
    world->AddSubSystem(Name("Particle"), new PhasedSubSystem("Particle", WorldSubSystemPhase::Effect, 0, log));
    world->AddSubSystem(Name("SimB"), new PhasedSubSystem("SimB", WorldSubSystemPhase::Simulation, 10, log));
    world->AddSubSystem(Name("SimA"), new PhasedSubSystem("SimA", WorldSubSystemPhase::Simulation, -5, log));
    world->AddSubSystem(Name("Animation"), new PhasedSubSystem("Animation", WorldSubSystemPhase::Pose, 0, log));
    world->AddSubSystem(Name("Input"), new PhasedSubSystem("Input", WorldSubSystemPhase::Input, 0, log));

    world->Tick(0.016f);

    const std::vector<std::string> expected = {
        "Pre:Input",  "Pre:SimA",  "Pre:SimB",  "Pre:Animation",  "Pre:Particle",  "Pre:Audio",
        "Tick:Input", "Tick:SimA", "Tick:SimB", "Tick:Animation", "Tick:Particle", "Tick:Audio",
        "Post:Input", "Post:SimA", "Post:SimB", "Post:Animation", "Post:Particle", "Post:Audio",
    };
    EXPECT_EQ(log, expected);
}

TEST(WorldSignalTest, SameFramePoseToEffectToPresentationSignalChain)
{
    struct ChainSubSystem final : public IWorldSubSystem, public IWorldSignalListener {
        ChainSubSystem(WorldSubSystemPhase inPhase, std::function<void(World &)> onTickFn, std::function<void(const WorldSignal &)> onSigFn)
            : phase(inPhase), onTick(std::move(onTickFn)), onSig(std::move(onSigFn))
        {
        }
        WorldSubSystemPhase GetTickPhase() const noexcept override { return phase; }
        void                OnAttachToWorld(World &w) override
        {
            world = &w;
            binder.Bind(this, &w);
        }
        void OnDetachFromWorld(World &) override
        {
            binder.Reset();
            world = nullptr;
        }
        void Tick(float) override
        {
            if (world && onTick)
                onTick(*world);
        }
        void OnWorldSignal(const WorldSignal &sig) override
        {
            if (onSig)
                onSig(sig);
        }

        WorldSubSystemPhase                    phase;
        World                                 *world = nullptr;
        EventBinder<IWorldSignalListener>      binder;
        std::function<void(World &)>           onTick;
        std::function<void(const WorldSignal &)> onSig;
    };

    WorldPtr                 world = World::CreateWorld();
    std::vector<std::string> trace;
    bool                     effectPending = false;
    const Uuid               actorId       = Uuid::Create();

    // Register in reverse order: Audio (Presentation), Particle (Effect), Animation (Pose).
    world->AddSubSystem(
        Name("Audio"),
        new ChainSubSystem(
            WorldSubSystemPhase::Presentation,
            [&](World &) { trace.push_back("Audio.Tick"); },
            [&](const WorldSignal &s) { trace.push_back("Audio.Rx:" + std::string(s.tag.GetStr())); }));

    world->AddSubSystem(
        Name("Particle"),
        new ChainSubSystem(
            WorldSubSystemPhase::Effect,
            [&](World &w) {
                trace.push_back("Particle.Tick");
                if (effectPending) {
                    effectPending = false;
                    WorldSignal secondary;
                    secondary.actor        = actorId;
                    secondary.sourceSystem = Name("Particle");
                    secondary.tag          = Name("sfx.spark_crackle");
                    w.DispatchSignal(secondary);
                }
            },
            [&](const WorldSignal &s) {
                if (s.tag == Name("vfx.blade_ignite")) {
                    trace.push_back("Particle.Rx:vfx.blade_ignite");
                    effectPending = true;
                }
            }));

    world->AddSubSystem(
        Name("Animation"),
        new ChainSubSystem(
            WorldSubSystemPhase::Pose,
            [&](World &w) {
                trace.push_back("Animation.Tick");
                WorldSignal primary;
                primary.actor        = actorId;
                primary.sourceSystem = Name("Animation");
                primary.tag          = Name("vfx.blade_ignite");
                w.DispatchSignal(primary);
            },
            nullptr));

    world->Tick(0.016f);

    const std::vector<std::string> expected = {
        "Animation.Tick",
        "Audio.Rx:vfx.blade_ignite",
        "Particle.Rx:vfx.blade_ignite",
        "Particle.Tick",
        "Audio.Rx:sfx.spark_crackle",
        "Audio.Tick",
    };
    EXPECT_EQ(trace, expected);
}
