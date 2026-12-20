//
// Created on 2026/12/19.
//

#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <utility>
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

        std::vector<WorldSignal>                 received;
        std::function<void(const WorldSignal &)> onSignal;
    };

    class ScheduledSubSystem final : public IWorldSubSystem {
    public:
        ScheduledSubSystem(std::string inLabel, WorldSubSystemSchedule inSchedule, std::vector<std::string> &inLog)
            : label(std::move(inLabel)), schedule(std::move(inSchedule)), log(inLog)
        {
        }

        WorldSubSystemSchedule GetTickSchedule() const override
        {
            return schedule;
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
        WorldSubSystemSchedule    schedule;
        std::vector<std::string> &log;
    };

    struct CustomGameplayPayload {
        int32_t damage = 0;
        bool    crit   = false;
    };

} // namespace

TEST(WorldSignalTest, DispatchesScopedToTargetWorldWithGenericParamsAndAnyPayload)
{
    WorldPtr worldA = World::CreateWorld();
    WorldPtr worldB = World::CreateWorld();

    RecordingSignalListener           listenerA;
    RecordingSignalListener           listenerB;
    EventBinder<IWorldSignalListener> binderA;
    EventBinder<IWorldSignalListener> binderB;
    binderA.Bind(&listenerA, worldA.Get());
    binderB.Bind(&listenerB, worldB.Get());

    Transform xform;
    xform.translation = Vector3{1.f, 2.f, 3.f};

    WorldSignal sig;
    sig.actor  = Uuid::Create();
    sig.source = Name("Gameplay");
    sig.name   = Name("combat.hit");
    sig.Set(Name("transform"), xform)
        .Set(Name("intensity"), 0.75f)
        .Set(Name("surface"), Name("metal"));
    sig.payload = Any(CustomGameplayPayload{42, true});

    EXPECT_TRUE(worldA->DispatchSignal(sig));
    ASSERT_EQ(listenerA.received.size(), 1u);
    EXPECT_TRUE(listenerB.received.empty());

    const auto &rx = listenerA.received[0];
    EXPECT_EQ(rx.world, worldA.Get());
    EXPECT_EQ(rx.actor, sig.actor);
    EXPECT_EQ(rx.source, Name("Gameplay"));
    EXPECT_EQ(rx.name, Name("combat.hit"));
    EXPECT_EQ(rx.depth, 0u);
    EXPECT_FLOAT_EQ(rx.Get<float>(Name("intensity")), 0.75f);
    EXPECT_EQ(rx.Get<Name>(Name("surface")), Name("metal"));
    ASSERT_NE(rx.Find<Transform>(Name("transform")), nullptr);
    EXPECT_FLOAT_EQ(rx.Find<Transform>(Name("transform"))->translation.z, 3.f);
    ASSERT_NE(rx.payload.GetAsConst<CustomGameplayPayload>(), nullptr);
    EXPECT_EQ(rx.payload.GetAsConst<CustomGameplayPayload>()->damage, 42);
    EXPECT_TRUE(rx.payload.GetAsConst<CustomGameplayPayload>()->crit);
}

TEST(WorldSignalTest, EnforcesReentrancyDepthLimit)
{
    WorldPtr world = World::CreateWorld();

    RecordingSignalListener           listener;
    EventBinder<IWorldSignalListener> binder;
    uint32_t                          rejectedCount = 0u;
    listener.onSignal                               = [&](const WorldSignal &incoming) {
        WorldSignal next;
        next.actor = incoming.actor;
        next.name  = Name("chain.step");
        if (!world->DispatchSignal(next)) {
            ++rejectedCount;
        }
    };
    binder.Bind(&listener, world.Get());

    WorldSignal root;
    root.name = Name("chain.root");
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

TEST(WorldSignalTest, SubSystemsTickInDeterministicNameAndGroupTopologicalOrder)
{
    WorldPtr                 world = World::CreateWorld();
    std::vector<std::string> log;

    // Attach in scrambled order, including a custom "Cloth" subsystem in group "Pose"
    // that orders after "Animation" without Framework, Particle, or Audio knowing about Cloth.
    world->AddSubSystem(Name("Audio"),
                        new ScheduledSubSystem("Audio", {Name("Presentation"), {Name("Pose"), Name("Effect")}, {}, 0}, log));
    world->AddSubSystem(Name("Particle"),
                        new ScheduledSubSystem("Particle", {Name("Effect"), {Name("Pose")}, {}, 0}, log));
    world->AddSubSystem(Name("Cloth"),
                        new ScheduledSubSystem("Cloth", {Name("Pose"), {Name("Animation")}, {}, 0}, log));
    world->AddSubSystem(Name("SimB"),
                        new ScheduledSubSystem("SimB", {Name("Simulation"), {}, {}, 10}, log));
    world->AddSubSystem(Name("SimA"),
                        new ScheduledSubSystem("SimA", {Name("Simulation"), {}, {}, -5}, log));
    world->AddSubSystem(Name("Animation"),
                        new ScheduledSubSystem("Animation", {Name("Pose"), {Name("Simulation")}, {}, 0}, log));
    world->AddSubSystem(Name("Input"),
                        new ScheduledSubSystem("Input", {Name("Input"), {}, {Name("Simulation"), Name("MissingOptional")}, 0}, log));

    world->Tick(0.016f);

    const std::vector<std::string> expected = {
        "Pre:Input",  "Pre:SimA",  "Pre:SimB",  "Pre:Animation",  "Pre:Cloth",  "Pre:Particle",  "Pre:Audio",
        "Tick:Input", "Tick:SimA", "Tick:SimB", "Tick:Animation", "Tick:Cloth", "Tick:Particle", "Tick:Audio",
        "Post:Input", "Post:SimA", "Post:SimB", "Post:Animation", "Post:Cloth", "Post:Particle", "Post:Audio",
    };
    EXPECT_EQ(log, expected);

    // Cyclic dependencies must break deterministically by (order, name) without hanging.
    WorldPtr                 cyclicWorld = World::CreateWorld();
    std::vector<std::string> cyclicLog;
    cyclicWorld->AddSubSystem(Name("B"), new ScheduledSubSystem("B", {{}, {Name("A")}, {}, 5}, cyclicLog));
    cyclicWorld->AddSubSystem(Name("A"), new ScheduledSubSystem("A", {{}, {Name("B")}, {}, 1}, cyclicLog));
    cyclicWorld->Tick(0.016f);
    const std::vector<std::string> cyclicExpected = {"Pre:A", "Pre:B", "Tick:A", "Tick:B", "Post:A", "Post:B"};
    EXPECT_EQ(cyclicLog, cyclicExpected);
}

TEST(WorldSignalTest, SameFramePoseToEffectToPresentationSignalChain)
{
    struct ChainSubSystem final : public IWorldSubSystem, public IWorldSignalListener {
        ChainSubSystem(WorldSubSystemSchedule inSchedule, std::function<void(World &)> onTickFn,
                       std::function<void(const WorldSignal &)> onSigFn)
            : schedule(std::move(inSchedule)), onTick(std::move(onTickFn)), onSig(std::move(onSigFn))
        {
        }
        WorldSubSystemSchedule GetTickSchedule() const override { return schedule; }
        void                   OnAttachToWorld(World &w) override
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

        WorldSubSystemSchedule                   schedule;
        World                                   *world = nullptr;
        EventBinder<IWorldSignalListener>        binder;
        std::function<void(World &)>             onTick;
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
            {Name("Presentation"), {Name("Pose"), Name("Effect")}, {}, 0},
            [&](World &) { trace.push_back("Audio.Tick"); },
            [&](const WorldSignal &s) { trace.push_back("Audio.Rx:" + std::string(s.name.GetStr())); }));

    world->AddSubSystem(
        Name("Particle"),
        new ChainSubSystem(
            {Name("Effect"), {Name("Pose")}, {}, 0},
            [&](World &w) {
                trace.push_back("Particle.Tick");
                if (effectPending) {
                    effectPending = false;
                    WorldSignal secondary;
                    secondary.actor  = actorId;
                    secondary.source = Name("Particle");
                    secondary.name   = Name("sfx.spark_crackle");
                    w.DispatchSignal(secondary);
                }
            },
            [&](const WorldSignal &s) {
                if (s.name == Name("vfx.blade_ignite")) {
                    trace.push_back("Particle.Rx:vfx.blade_ignite");
                    effectPending = true;
                }
            }));

    world->AddSubSystem(
        Name("Animation"),
        new ChainSubSystem(
            {Name("Pose"), {}, {}, 0},
            [&](World &w) {
                trace.push_back("Animation.Tick");
                WorldSignal primary;
                primary.actor  = actorId;
                primary.source = Name("Animation");
                primary.name   = Name("vfx.blade_ignite");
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
