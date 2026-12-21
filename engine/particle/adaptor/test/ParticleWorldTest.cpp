#include <content/assets/WorldAsset.h>
#include <core/archive/MemoryStreamArchive.h>
#include <framework/interface/Interface.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>
#include <framework/world/WorldSubSystemRegistry.h>
#include <gtest/gtest.h>
#include <limits>
#include <particle/ParticleCompiler.h>
#include <particle/ParticleGpuContract.h>
#include <particle/ParticleSystemDesc.h>
#include <particle/ParticleTypes.h>
#include <particle/ParticleView.h>
#include <particle/assets/ParticleEffectAsset.h>
#include <particle/assets/ParticlePreviewEffectRegistry.h>
#include <particle/world/ParticleComponent.h>
#include <particle/world/ParticleCueComponent.h>
#include <particle/world/ParticleSystem.h>
#include <particle/world/ParticleWorldConfig.h>

#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

using namespace sky;
using namespace sky::particle;

namespace {
    class ParticleWorldPersistence : public testing::Test {
    protected:
        void SetUp() override
        {
            auto       &registry = WorldSubSystemRegistry::Get();
            const auto *schema   = registry.GetPersistentSchema(Name(ParticleSystem::NAME.data()), false);
            ASSERT_NE(schema, nullptr);
            auto registration    = *schema;
            registration.factory = [](World &, const Any &config) -> std::unique_ptr<IWorldSubSystem> {
                const auto *value = config.GetAsConst<ParticleWorldConfig>();
                if (config && !value)
                    return {};
                auto system = std::make_unique<ParticleSystem>();
                if (!system->SetConfig(value ? *value : ParticleWorldConfig{}))
                    return {};
                return system;
            };
            registered = registry.Register(Name(ParticleSystem::NAME.data()), std::move(registration));
            ASSERT_TRUE(registered);
        }

        void TearDown() override
        {
            if (registered)
                WorldSubSystemRegistry::Get().Unregister(Name(ParticleSystem::NAME.data()));
        }

        std::string LegacySource(std::string_view omitted = {}) const
        {
            const std::pair<std::string_view, std::string> fields[] = {{"effect", "\"" + effectId.ToString() + "\""},
                                                                       {"autoplay", "false"},
                                                                       {"visible", "false"},
                                                                       {"rateScale", "2.5"},
                                                                       {"budget", "37"}};
            std::ostringstream                             json;
            json << R"({"assetRoots":[],"subSystems":[{"name":"Particle","enabled":true}],"actors":[{"uuid":")" << actorId.ToString()
                 << R"(","name":"Legacy particles","components":[{"type":")" << TypeInfo<ParticleComponent>::RegisteredId().ToString()
                 << R"(","data":{"classId":")" << TypeInfo<ParticleComponentData>::RegisteredId().ToString() << R"(","elements":{)";
            bool first = true;
            for (const auto &[name, value] : fields) {
                if (name == omitted)
                    continue;
                if (!first)
                    json << ',';
                json << '"' << name << "\":" << value;
                first = false;
            }
            json << R"(}}}]}]})";
            return json.str();
        }

        static bool Cook(std::string_view source, WorldAssetData &output, std::string &error)
        {
            IMemoryArchive stream(source.data(), source.size());
            return CookWorldJson(stream, output, error);
        }

        static std::string Encode(const WorldAssetData &data)
        {
            OMemoryArchive      stream;
            BinaryOutputArchive archive(stream);
            data.Save(archive);
            EXPECT_TRUE(archive.IsValid());
            return {stream.Data(), stream.Size()};
        }

        const Uuid actorId    = Uuid::Create();
        const Uuid effectId   = Uuid::Create();
        bool       registered = false;
    };

    class MockGpuCaps final : public IParticleGpuCapabilityProvider {
    public:
        ParticleGpuCapabilities caps;
        ParticleGpuCapabilities GetCapabilities() const noexcept override
        {
            return caps;
        }
    };

    std::shared_ptr<ParticleEffectAssetData> CompilePreview(const ParticleSystemDesc &desc)
    {
        const auto compiled = CompileParticleSystem(desc);
        EXPECT_TRUE(compiled.succeeded);
        auto data    = std::make_shared<ParticleEffectAssetData>();
        data->system = compiled.system;
        data->valid  = compiled.succeeded;
        return data;
    }
} // namespace

TEST_F(ParticleWorldPersistence, LegacySourceDefaultsNewFieldsThroughWorldCookAndColdInstantiation)
{
    WorldAssetData cooked;
    std::string    error;
    ASSERT_TRUE(Cook(LegacySource(), cooked, error)) << error;
    const auto         bytes = Encode(cooked);
    IMemoryArchive     stream(bytes.data(), bytes.size());
    BinaryInputArchive archive(stream);
    WorldAssetData     loaded;
    loaded.Load(archive);
    ASSERT_TRUE(archive.IsValid());
    ASSERT_TRUE(loaded.IsLoadValid()) << loaded.GetLoadError();
    WorldPtr world;
    ASSERT_TRUE(InstantiateWorldAsset(loaded, world, error)) << error;
    ASSERT_NE(world->GetSubSystem(Name(ParticleSystem::NAME.data())), nullptr);
    auto *const actor = world->GetActorByUuid(actorId);
    ASSERT_NE(actor, nullptr);
    const auto *component = actor->GetComponent<ParticleComponent>();
    ASSERT_NE(component, nullptr);
    ParticleComponentData expected;
    expected.effect    = TaggedAssetRef<"ParticleEffect">(effectId);
    expected.autoplay  = false;
    expected.visible   = false;
    expected.rateScale = 2.5f;
    expected.budget    = 37u;
    EXPECT_EQ(component->GetData(), expected);
    EXPECT_TRUE(component->GetAttachment());
}

TEST_F(ParticleWorldPersistence, MissingOriginalFieldsRejectCookAndPreserveValidOutput)
{
    WorldAssetData cooked;
    std::string    error;
    ASSERT_TRUE(Cook(LegacySource(), cooked, error)) << error;
    const auto retained = Encode(cooked);
    for (const auto *field : {"effect", "autoplay", "visible", "rateScale", "budget"}) {
        SCOPED_TRACE(field);
        EXPECT_FALSE(Cook(LegacySource(field), cooked, error));
        EXPECT_NE(error.find("Missing required World field"), std::string::npos);
        EXPECT_EQ(Encode(cooked), retained);
    }
    WorldPtr world;
    ASSERT_TRUE(InstantiateWorldAsset(cooked, world, error)) << error;
    auto *const actor = world->GetActorByUuid(actorId);
    ASSERT_NE(actor, nullptr);
    const auto *component = actor->GetComponent<ParticleComponent>();
    ASSERT_NE(component, nullptr);
    EXPECT_EQ(component->GetEffect(), effectId);
    EXPECT_EQ(component->GetBudget(), 37u);
}

TEST(ParticleWorld, InMemoryPreviewEffectDrivesSimulationWithoutACookedProduct)
{
    ParticleSystemDesc desc;
    desc.settings.fixedBounds = {{-1.f, -1.f, -1.f}, {1.f, 1.f, 1.f}};
    auto emitter              = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("spark"));
    emitter.capacity          = 32u;
    emitter.emitterUpdate     = {ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatConst(40.f)}}};
    desc.emitters.push_back(std::move(emitter));
    const auto data = CompilePreview(desc);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor();
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);
    world->StartSimulation();
    world->Tick(0.f);
    world->Tick(0.1f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);

    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world->Tick(0.1f);
    EXPECT_EQ(system->GetActiveParticleCount(), 0u);
    world.Reset(nullptr);
}

TEST(ParticleWorld, MultiEmitterUserParamOverridesAssetLodAndExplicitGpuFallbackTelemetry)
{
    ParticleSystemDesc desc;
    desc.settings.lod = {10.f, 20.f, 0.25f, 30.f};
    desc.userParameters.push_back(ParticleUserParamDesc{Name("rate"), ParticleUserParamType::FLOAT, 10.f});

    auto a          = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("sparks"));
    a.simTarget     = ParticleSimTarget::GPU;
    a.capacity      = 64u;
    a.emitterUpdate = {ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatUserParam("rate")}}};
    auto b          = MakeParticleEmitterPreset(ParticlePresetKind::SOFT_SMOKE, Name("smoke"));
    b.simTarget     = ParticleSimTarget::CPU;
    b.capacity      = 64u;
    b.emitterUpdate = {ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatConst(20.f)}}};
    desc.emitters.push_back(std::move(a));
    desc.emitters.push_back(std::move(b));
    const auto data = CompilePreview(desc);

    class SingleView final : public IParticleViewProvider {
    public:
        ParticleViewInfo view{{0.f, 0.f, 0.f}, true, Uuid::Create()};
        bool             GetView(const Uuid &, ParticleViewInfo &out) const override
        {
            out = view;
            return view.valid;
        }
    } viewProvider;
    Interface<IParticleViewProvider>::Get()->Register(viewProvider);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor("MultiEmitter");
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);
    component->SetUserParamOverrides({ParticleUserParamValue{Name("rate"), ParticleUserParamType::FLOAT, 40.f}});
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);

    // Without GPU capability provider, GPU emitter explicitly falls back to CPU with fallbackReason.
    world->StartSimulation();
    world->Tick(0.25f);
    auto telemetry = system->CollectRuntimeTelemetry();
    ASSERT_EQ(telemetry.size(), 1u);
    ASSERT_EQ(telemetry[0].emitters.size(), 2u);
    EXPECT_EQ(telemetry[0].emitters[0].requestedSimTarget, ParticleSimTarget::GPU);
    EXPECT_EQ(telemetry[0].emitters[0].actualSimTarget, ParticleSimTarget::CPU);
    EXPECT_FALSE(telemetry[0].emitters[0].fallbackReason.empty());
    EXPECT_EQ(telemetry[0].emitters[0].aliveCount, 10u); // 40/s * 0.25s = 10 from UserParam override
    EXPECT_EQ(telemetry[0].emitters[1].aliveCount, 5u);  // 20/s * 0.25s = 5

    // Asset-level settings.lod culls at distance >= 30 even when world cullDistance is 250.
    viewProvider.view.position = {35.f, 0.f, 0.f};
    world->Tick(0.1f);
    telemetry = system->CollectRuntimeTelemetry();
    ASSERT_EQ(telemetry.size(), 1u);
    EXPECT_TRUE(telemetry[0].culled);
    viewProvider.view.position = {0.f, 0.f, 0.f};

    // Disabling an emitter in the asset stops only that emitter.
    desc.emitters[0].enabled = false;
    const auto disabledData  = CompilePreview(desc);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, disabledData);
    world->Tick(0.25f);
    telemetry = system->CollectRuntimeTelemetry();
    EXPECT_FALSE(telemetry[0].emitters[0].enabled);
    EXPECT_EQ(telemetry[0].emitters[0].aliveCount, 0u);
    EXPECT_TRUE(telemetry[0].emitters[1].enabled);
    EXPECT_GT(telemetry[0].emitters[1].aliveCount, 0u);

    // Register GPU capability provider and verify GPU emitter takes GPU path on reload.
    MockGpuCaps gpuCaps;
    gpuCaps.caps = {true, true, true, true};
    Interface<IParticleGpuCapabilityProvider>::Get()->Register(gpuCaps);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);
    world->Tick(0.1f);
    telemetry = system->CollectRuntimeTelemetry();
    EXPECT_EQ(telemetry[0].emitters[0].actualSimTarget, ParticleSimTarget::GPU);
    EXPECT_TRUE(telemetry[0].emitters[0].fallbackReason.empty());
    EXPECT_EQ(telemetry[0].emitters[1].actualSimTarget, ParticleSimTarget::CPU);

    Interface<IParticleGpuCapabilityProvider>::Get()->UnRegister();
    Interface<IParticleViewProvider>::Get()->UnRegister();
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, GpuRibbonEmitterRunsNativelyOnGpuWhenSupported)
{
    ParticleSystemDesc desc;
    auto               ribbonEm = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("gpu_ribbon"));
    ribbonEm.simTarget          = ParticleSimTarget::GPU;
    ribbonEm.renderers.push_back(ParticleRendererNode{Name("ribbon"), true, RibbonRendererConfig{}});
    desc.emitters.push_back(std::move(ribbonEm));
    const auto compiled = CompileParticleSystem(desc);
    ASSERT_TRUE(compiled.succeeded);

    auto data     = std::make_shared<ParticleEffectAssetData>();
    data->version = 1u;
    data->system  = compiled.system;
    data->valid   = true;

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor("GpuRibbonNative");
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);

    MockGpuCaps gpuCaps;
    gpuCaps.caps = {true, true, true, true};
    Interface<IParticleGpuCapabilityProvider>::Get()->Register(gpuCaps);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);

    world->StartSimulation();
    world->Tick(0.25f);
    const auto telemetry = system->CollectRuntimeTelemetry();
    ASSERT_EQ(telemetry.size(), 1u);
    ASSERT_EQ(telemetry[0].emitters.size(), 1u);
    EXPECT_EQ(telemetry[0].emitters[0].requestedSimTarget, ParticleSimTarget::GPU);
    EXPECT_EQ(telemetry[0].emitters[0].actualSimTarget, ParticleSimTarget::GPU);
    EXPECT_TRUE(telemetry[0].emitters[0].fallbackReason.empty());
    EXPECT_FALSE(telemetry[0].emitters[0].budgetStarved);

    Interface<IParticleGpuCapabilityProvider>::Get()->UnRegister();
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, SeparateGpuBudgetPreventsStarvingDownstreamCpuEmitters)
{
    ParticleSystemDesc desc;
    auto               gpuHeavy = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("gpu_heavy"));
    gpuHeavy.simTarget          = ParticleSimTarget::GPU;
    gpuHeavy.capacity           = 65536u; // Would have consumed 100% of old shared 65536 budget!
    auto cpuTail                = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("cpu_tail"));
    cpuTail.simTarget           = ParticleSimTarget::CPU;
    cpuTail.capacity            = 128u;
    cpuTail.emitterUpdate       = {ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatConst(100.f)}}};
    desc.emitters.push_back(std::move(gpuHeavy));
    desc.emitters.push_back(std::move(cpuTail));
    const auto data = CompilePreview(desc);

    MockGpuCaps gpuCaps;
    gpuCaps.caps = {true, true, true, true};
    Interface<IParticleGpuCapabilityProvider>::Get()->Register(gpuCaps);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor("BudgetTest");
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);

    world->StartSimulation();
    world->Tick(0.2f);
    const auto telemetry = system->CollectRuntimeTelemetry();
    ASSERT_EQ(telemetry.size(), 1u);
    ASSERT_EQ(telemetry[0].emitters.size(), 2u);
    EXPECT_EQ(telemetry[0].emitters[0].actualSimTarget, ParticleSimTarget::GPU);
    EXPECT_EQ(telemetry[0].emitters[1].actualSimTarget, ParticleSimTarget::CPU);
    EXPECT_GT(telemetry[0].emitters[1].aliveCount, 0u);
    EXPECT_FALSE(telemetry[0].emitters[1].budgetStarved);

    Interface<IParticleGpuCapabilityProvider>::Get()->UnRegister();
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, SubEmitterOrderRunsParentBeforeChildEvenWhenListedSecond)
{
    ParticleSystemDesc desc;
    // List child BEFORE parent in asset to verify topological ordering!
    auto child          = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("child"));
    child.simTarget     = ParticleSimTarget::CPU;
    child.emitterUpdate.clear();

    auto parent          = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("parent"));
    parent.simTarget     = ParticleSimTarget::CPU;
    parent.emitterUpdate = {ParticleStageOpNode{Name("b"), true, SpawnBurstOp{0.f, 5u, 5u, 1u, 0.f, 1.f}}};
    parent.subEmitters.push_back(ParticleSubEmitterRule{Name("child"), ParticleEventTrigger::ON_BIRTH, 2u, 1.f, 0.5f, true, 0.f});

    desc.emitters.push_back(std::move(child));
    desc.emitters.push_back(std::move(parent));
    const auto data = CompilePreview(desc);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor("SubEmitterOrder");
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);

    world->StartSimulation();
    world->Tick(0.05f);
    const auto telemetry = system->CollectRuntimeTelemetry();
    ASSERT_EQ(telemetry.size(), 1u);
    ASSERT_EQ(telemetry[0].emitters.size(), 2u);
    EXPECT_EQ(telemetry[0].emitters[0].aliveCount, 10u); // child spawned 5 * 2 on the VERY SAME tick!
    EXPECT_EQ(telemetry[0].emitters[1].aliveCount, 5u);  // parent

    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, ComponentLifecycleAndDetachAreStableWithoutAnEffect)
{
    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor();
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    EXPECT_TRUE(component->GetAttachment());
    component->SetEffect(Uuid::Create());
    world->StartSimulation();
    world->Tick(0.1f);
    EXPECT_EQ(system->GetActiveParticleCount(), 0u);
    actor->RemoveComponent<ParticleComponent>();
    world->Tick(0.1f);
    EXPECT_EQ(system->GetActiveParticleCount(), 0u);
    world.Reset(nullptr);
}

TEST(ParticleWorld, ConfigValidationRangeIsExplicit)
{
    ParticleWorldConfig config;
    std::string         error;
    config.maxParticles = 0u;
    EXPECT_FALSE(ValidateParticleWorldConfig(config, error));
    config.maxParticles = 16u * 1024u * 1024u + 1u;
    EXPECT_FALSE(ValidateParticleWorldConfig(config, error));
    config.maxParticles = 1024u;
    EXPECT_TRUE(ValidateParticleWorldConfig(config, error));
    EXPECT_TRUE(error.empty());
    config.lodMinRate = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(ValidateParticleWorldConfig(config, error));
    config.lodMinRate = .5f;
    config.lodEnd     = config.lodStart - 1.f;
    EXPECT_FALSE(ValidateParticleWorldConfig(config, error));
}

TEST(ParticleWorld, GpuOnceDrainsBeforeCompleteAndPausedParentSuppressesSubEmitterLinks)
{
    struct CaptureSink final : public IParticleRenderSink {
        void Submit(std::shared_ptr<const ParticleRenderFrame> frame) override { lastFrame = std::move(frame); }
        void RemoveWorld(const Uuid &) override { lastFrame.reset(); }
        std::shared_ptr<const ParticleRenderFrame> lastFrame;
    };

    ParticleSystemDesc desc;
    auto               parent = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("parent_gpu"));
    parent.simTarget          = ParticleSimTarget::GPU;
    parent.emitterInit        = {ParticleStageOpNode{Name("life"), true,
                                                     EmitterLifecycleOp{0.2f, 0.f, ParticleLoopMode::ONCE, 1u,
                                                                        ParticleCompletionMode::COMPLETE_WHEN_EMPTY}}};
    parent.emitterUpdate      = {ParticleStageOpNode{Name("burst"), true, SpawnBurstOp{0.f, 4u, 4u, 1u, 0.f, 1.f}}};
    parent.particleSpawn      = {ParticleStageOpNode{Name("init"), true, InitAttributesOp{MakeFloatConst(0.5f)}}};
    parent.subEmitters.push_back(ParticleSubEmitterRule{Name("child_gpu"), ParticleEventTrigger::ON_DEATH, 2u, 1.f, 0.3f, true, 0.f});

    auto child          = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("child_gpu"));
    child.simTarget     = ParticleSimTarget::GPU;
    child.emitterUpdate.clear();

    desc.emitters.push_back(std::move(parent));
    desc.emitters.push_back(std::move(child));
    const auto data = CompilePreview(desc);

    MockGpuCaps gpuCaps;
    gpuCaps.caps = {true, true, true, true};
    CaptureSink sink;
    Interface<IParticleGpuCapabilityProvider>::Get()->Register(gpuCaps);
    Interface<IParticleRenderSink>::Get()->Register(sink);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);
    auto *actor = world->CreateActor("GpuDrainAndLinkTest");
    ASSERT_TRUE(actor);
    auto *component = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(component);
    const Uuid effectId = Uuid::Create();
    component->SetEffect(effectId);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, data);

    world->StartSimulation();
    // Tick past duration=0.2s while particle lifetime=0.5s is still draining -> parent MUST stay COMPLETING and simulating!
    world->Tick(0.25f);
    ASSERT_TRUE(sink.lastFrame);
    ASSERT_EQ(sink.lastFrame->gpuFrames.size(), 2u);
    EXPECT_TRUE(sink.lastFrame->gpuFrames[0].simulateThisFrame);
    EXPECT_EQ(sink.lastFrame->gpuFrames[1].incomingSubEmitters.size(), 1u);
    auto tel = system->CollectRuntimeTelemetry();
    EXPECT_EQ(tel[0].emitters[0].lifecycleState, ParticleEmitterLifecycleState::COMPLETING);

    // Pause autoplay -> parent stops simulating and MUST NOT emit stale GPU->GPU sub-emitter link!
    component->SetAutoplay(false);
    world->Tick(0.1f);
    ASSERT_TRUE(sink.lastFrame);
    ASSERT_EQ(sink.lastFrame->gpuFrames.size(), 2u);
    EXPECT_FALSE(sink.lastFrame->gpuFrames[0].simulateThisFrame);
    EXPECT_TRUE(sink.lastFrame->gpuFrames[1].incomingSubEmitters.empty());

    // Resume and drain past particle lifetime -> parent transitions cleanly to COMPLETE.
    component->SetAutoplay(true);
    world->Tick(0.6f);
    world->Tick(0.1f);
    tel = system->CollectRuntimeTelemetry();
    EXPECT_EQ(tel[0].emitters[0].lifecycleState, ParticleEmitterLifecycleState::COMPLETE);

    Interface<IParticleRenderSink>::Get()->UnRegister();
    Interface<IParticleGpuCapabilityProvider>::Get()->UnRegister();
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, EmitsLifecycleBurstAggregatedDeathSignalsAndDrivesParticleCueComponent)
{
    struct SignalRecorder final : public IWorldSignalListener {
        std::vector<WorldSignal> signals;
        void OnWorldSignal(const WorldSignal &signal) override { signals.push_back(signal); }
    };

    // 1. Source emitter with EMITTER_ACTIVE_STATE, ON_BURST, and ON_PARTICLE_DEATH (CENTROID).
    ParticleSystemDesc srcDesc;
    srcDesc.settings.fixedBounds = {{-10.f, -10.f, -10.f}, {10.f, 10.f, 10.f}};
    auto srcEm                   = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("fire"));
    srcEm.simTarget              = ParticleSimTarget::CPU;
    srcEm.simSpace               = ParticleSimSpace::WORLD;
    srcEm.capacity               = 32u;
    srcEm.emitterInit            = {ParticleStageOpNode{Name("life"), true,
                                                        EmitterLifecycleOp{2.0f, 0.f, ParticleLoopMode::INFINITE, 1u}}};
    srcEm.emitterUpdate          = {ParticleStageOpNode{Name("burst"), true, SpawnBurstOp{0.f, 4u, 4u, 1u, 0.f, 1.f}}};
    InitAttributesOp srcInit;
    srcInit.lifetime  = MakeFloatConst(0.15f);
    srcInit.size      = MakeFloatConst(0.5f);
    srcEm.particleSpawn = {ParticleStageOpNode{Name("init"), true, srcInit}};
    srcEm.solverUpdate.clear();

    ParticleEmitterSignalRule activeRule;
    activeRule.trigger     = ParticleSignalTrigger::EMITTER_ACTIVE_STATE;
    activeRule.tag         = Name("sfx.fire_loop");
    activeRule.payloadJson = "loop";

    ParticleEmitterSignalRule burstRule;
    burstRule.trigger     = ParticleSignalTrigger::ON_BURST;
    burstRule.tag         = Name("sfx.fire_burst");
    burstRule.payloadJson = "burst";

    ParticleEmitterSignalRule deathRule;
    deathRule.trigger            = ParticleSignalTrigger::ON_PARTICLE_DEATH;
    deathRule.aggregation        = ParticleSignalAggregation::CENTROID;
    deathRule.tag                = Name("sfx.fire_pop");
    deathRule.minIntervalSeconds = 0.f;
    deathRule.maxSignalsPerFrame = 4u;
    deathRule.referenceCount     = 4u;

    srcEm.signals = {activeRule, burstRule, deathRule};
    srcDesc.emitters.push_back(std::move(srcEm));
    const auto srcData = CompilePreview(srcDesc);

    // 2. Cue effect spawned by ParticleCueComponent upon receiving WorldSignal.
    ParticleSystemDesc cueDesc;
    cueDesc.settings.fixedBounds = {{-10.f, -10.f, -10.f}, {10.f, 10.f, 10.f}};
    auto cueEm                   = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("cue_spark"));
    cueEm.simTarget              = ParticleSimTarget::CPU;
    cueEm.capacity               = 32u;
    cueEm.emitterInit            = {ParticleStageOpNode{Name("life"), true,
                                                        EmitterLifecycleOp{2.0f, 0.f, ParticleLoopMode::INFINITE, 1u}}};
    cueEm.emitterUpdate          = {ParticleStageOpNode{Name("burst"), true, SpawnBurstOp{0.f, 3u, 3u, 1u, 0.f, 1.f}},
                                    ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatConst(20.f)}}};
    InitAttributesOp cueInit;
    cueInit.lifetime    = MakeFloatConst(0.5f);
    cueEm.particleSpawn = {ParticleStageOpNode{Name("init"), true, cueInit}};
    cueDesc.emitters.push_back(std::move(cueEm));
    const auto cueData = CompilePreview(cueDesc);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    EXPECT_EQ(system->GetTickSchedule().group, Name("Effect"));
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);

    SignalRecorder                         recorder;
    EventBinder<IWorldSignalListener>      binder;
    binder.Bind(&recorder, world.Get());

    auto *actor = world->CreateActor("Campfire");
    ASSERT_TRUE(actor);
    auto *tx = actor->GetComponent<TransformComponent>();
    ASSERT_NE(tx, nullptr);
    tx->SetWorldTranslation(Vector3{3.f, 1.f, -2.f});
    auto *comp = actor->AddComponent<ParticleComponent>();
    ASSERT_TRUE(comp);
    const Uuid srcEffectId = Uuid::Create();
    comp->SetEffect(srcEffectId);

    auto *cueActor = world->CreateActor("SlashCueHolder");
    ASSERT_TRUE(cueActor);
    auto *cueComp = cueActor->AddComponent<ParticleCueComponent>();
    ASSERT_TRUE(cueComp);
    const Uuid cueEffectId = Uuid::Create();
    {
        ParticleCueBankData bank;
        bank.listenSelf = true;
        ParticleCueEntry burstEntry;
        burstEntry.signalTag     = "vfx.hit_spark";
        burstEntry.effect        = TaggedAssetRef<"ParticleEffect">(cueEffectId);
        burstEntry.mode          = ParticleCueMode::BurstAtSignal;
        burstEntry.burstDuration = 0.2f;
        ParticleCueEntry stateEntry;
        stateEntry.signalTag            = "vfx.sword_trail";
        stateEntry.effect               = TaggedAssetRef<"ParticleEffect">(cueEffectId);
        stateEntry.mode                 = ParticleCueMode::StateWindowFollow;
        stateEntry.followStateTransform = true;
        bank.cues.push_back(burstEntry);
        bank.cues.push_back(stateEntry);
        cueComp->SetListenSelf(true);
        cueComp->SetCues(bank.cues);

        std::vector<ComponentAssetReference> cueRefs;
        CollectPersistentAssetReferences(TypeInfoObj<ParticleCueBankData>::Get()->RtInfo(), &bank, cueRefs);
        ASSERT_EQ(cueRefs.size(), 1u);
        EXPECT_EQ(cueRefs[0].uuid, cueEffectId);
        EXPECT_EQ(cueRefs[0].type, "ParticleEffect");
    }

    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), srcEffectId, srcData);
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), cueEffectId, cueData);

    const size_t initialActorCount = world->GetActors().size();
    world->StartSimulation();

    // Tick 1: emitter spawns 4 particles -> emits EMITTER_ACTIVE_STATE StateBegin + ON_BURST Instant.
    world->Tick(0.05f);
    bool sawBegin = false;
    bool sawBurst = false;
    for (const auto &s : recorder.signals) {
        const Name phase = s.Get<Name>(Name("phase"));
        if (s.name == Name("sfx.fire_loop") && phase == Name("StateBegin"))
            sawBegin = true;
        if (s.name == Name("sfx.fire_burst") && (phase.Empty() || phase == Name("Instant")))
            sawBurst = true;
    }
    EXPECT_TRUE(sawBegin);
    EXPECT_TRUE(sawBurst);

    // Tick 2: advance past lifetime=0.15s -> all 4 particles die simultaneously and aggregate into 1 CENTROID signal!
    recorder.signals.clear();
    world->Tick(0.2f);
    uint32_t popCount = 0u;
    bool     sawTick  = false;
    for (const auto &s : recorder.signals) {
        const Name phase = s.Get<Name>(Name("phase"));
        if (s.name == Name("sfx.fire_loop") && phase == Name("StateTick"))
            sawTick = true;
        if (s.name == Name("sfx.fire_pop") && (phase.Empty() || phase == Name("Instant"))) {
            ++popCount;
            EXPECT_NEAR(s.Get<float>(Name("intensity")), 1.0f, 1e-4f);
        }
    }
    EXPECT_TRUE(sawTick);
    EXPECT_EQ(popCount, 1u);

    // Dispatch external WorldSignals to ParticleCueComponent (BurstAtSignal + StateWindowFollow) without creating World actors.
    Transform hitTr;
    hitTr.translation = Vector3{5.f, 2.f, 1.f};
    WorldSignal hitSig;
    hitSig.actor = cueActor->GetUuid();
    hitSig.name  = Name("vfx.hit_spark");
    hitSig.Set(Name("transform"), hitTr);
    world->DispatchSignal(hitSig);

    const Uuid trailStateId = Uuid::Create();
    Transform  trailTr;
    trailTr.translation = Vector3{1.f, 1.f, 1.f};
    WorldSignal trailBegin;
    trailBegin.actor = cueActor->GetUuid();
    trailBegin.name  = Name("vfx.sword_trail");
    trailBegin.Set(Name("phase"), Name("StateBegin"))
        .Set(Name("stateId"), trailStateId)
        .Set(Name("transform"), trailTr);
    world->DispatchSignal(trailBegin);

    world->Tick(0.05f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);
    EXPECT_EQ(world->GetActors().size(), initialActorCount);

    trailTr.translation = Vector3{2.f, 1.f, 1.f};
    WorldSignal trailTick = trailBegin;
    trailTick.Set(Name("phase"), Name("StateTick")).Set(Name("transform"), trailTr);
    world->DispatchSignal(trailTick);

    WorldSignal trailEnd = trailTick;
    trailEnd.Set(Name("phase"), Name("StateEnd")).Set(Name("endReason"), Name("Completed"));
    world->DispatchSignal(trailEnd);

    // Stop simulation -> emitter active state MUST flush balanced StateEnd(Reset).
    recorder.signals.clear();
    world->StopSimulation();
    bool sawEnd = false;
    for (const auto &s : recorder.signals) {
        if (s.name == Name("sfx.fire_loop") && s.Get<Name>(Name("phase")) == Name("StateEnd") &&
            s.Get<Name>(Name("endReason")) == Name("Reset")) {
            sawEnd = true;
        }
    }
    EXPECT_TRUE(sawEnd);
    EXPECT_EQ(world->GetActors().size(), initialActorCount);

    binder.Reset();
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), srcEffectId);
    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), cueEffectId);
    world.Reset(nullptr);
}

TEST(ParticleWorld, ParticleCueDrainsAndReclaimsBurstAndStateWindowInstances)
{
    ParticleSystemDesc cueDesc;
    cueDesc.settings.fixedBounds = {{-10.f, -10.f, -10.f}, {10.f, 10.f, 10.f}};
    auto cueEm                   = MakeParticleEmitterPreset(ParticlePresetKind::SPARKS, Name("cue_drain"));
    cueEm.simTarget              = ParticleSimTarget::CPU;
    cueEm.simSpace               = ParticleSimSpace::WORLD;
    cueEm.capacity               = 64u;
    cueEm.emitterInit            = {ParticleStageOpNode{Name("life"), true,
                                                        EmitterLifecycleOp{5.0f, 0.f, ParticleLoopMode::INFINITE, 1u}}};
    cueEm.emitterUpdate          = {ParticleStageOpNode{Name("burst"), true, SpawnBurstOp{0.f, 4u, 4u, 1u, 0.f, 1.f}},
                                    ParticleStageOpNode{Name("rate"), true, SpawnRateOp{MakeFloatConst(30.f)}}};
    InitAttributesOp cueInit;
    cueInit.lifetime    = MakeFloatConst(0.20f);
    cueInit.size        = MakeFloatConst(0.25f);
    cueEm.particleSpawn = {ParticleStageOpNode{Name("init"), true, cueInit}};
    cueDesc.emitters.push_back(std::move(cueEm));
    const auto cueData = CompilePreview(cueDesc);

    CounterPtr<World> world(World::CreateWorld());
    ASSERT_TRUE(world);
    auto *system = new ParticleSystem();
    world->AddSubSystem(Name(ParticleSystem::NAME.data()), system);

    auto *actor = world->CreateActor("WarriorCue");
    ASSERT_TRUE(actor);
    auto *cueComp = actor->AddComponent<ParticleCueComponent>();
    ASSERT_TRUE(cueComp);
    const Uuid effectId = Uuid::Create();

    ParticleCueEntry burstEntry;
    burstEntry.signalTag     = "vfx.burst";
    burstEntry.effect        = TaggedAssetRef<"ParticleEffect">(effectId);
    burstEntry.mode          = ParticleCueMode::BurstAtSignal;
    burstEntry.burstDuration = 0.10f;

    ParticleCueEntry stateEntry;
    stateEntry.signalTag            = "vfx.trail";
    stateEntry.effect               = TaggedAssetRef<"ParticleEffect">(effectId);
    stateEntry.mode                 = ParticleCueMode::StateWindowFollow;
    stateEntry.followStateTransform = true;

    cueComp->SetListenSelf(true);
    cueComp->SetCues({burstEntry, stateEntry});
    ParticlePreviewEffectRegistry::Get()->Set(world->GetRuntimeId(), effectId, cueData);

    world->StartSimulation();

    // 1. BurstAtSignal emits particles, then stops spawning after burstDuration and drains naturally to 0.
    WorldSignal burstSig;
    burstSig.actor = actor->GetUuid();
    burstSig.name  = Name("vfx.burst");
    world->DispatchSignal(burstSig);
    EXPECT_EQ(system->GetActiveCueInstanceCount(), 1u);

    world->Tick(0.05f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);
    EXPECT_EQ(system->GetActiveCueInstanceCount(), 1u);

    // Advance past burstDuration (0.10s) and particle lifetime (0.20s): particles must keep aging and die.
    for (int i = 0; i < 12; ++i) {
        world->Tick(0.05f);
    }
    EXPECT_EQ(system->GetActiveParticleCount(), 0u);
    EXPECT_EQ(system->GetActiveCueInstanceCount(), 0u);

    // 2. StateWindowFollow stays alive across StateTick, then drains naturally after StateEnd without freezing.
    const Uuid  stateId = Uuid::Create();
    Transform   tr;
    tr.translation = Vector3{1.f, 1.f, 1.f};
    WorldSignal beginSig;
    beginSig.actor = actor->GetUuid();
    beginSig.name  = Name("vfx.trail");
    beginSig.Set(Name("phase"), Name("StateBegin")).Set(Name("stateId"), stateId).Set(Name("transform"), tr);
    world->DispatchSignal(beginSig);

    world->Tick(0.05f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);
    EXPECT_EQ(system->GetActiveCueInstanceCount(), 1u);

    tr.translation = Vector3{2.f, 1.f, 1.f};
    WorldSignal tickSig = beginSig;
    tickSig.Set(Name("phase"), Name("StateTick")).Set(Name("transform"), tr);
    world->DispatchSignal(tickSig);
    world->Tick(0.05f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);

    WorldSignal endSig = tickSig;
    endSig.Set(Name("phase"), Name("StateEnd")).Set(Name("endReason"), Name("Completed"));
    world->DispatchSignal(endSig);

    // Immediately after StateEnd particles are still draining (not popped), then reach 0 after lifetime expires.
    world->Tick(0.05f);
    EXPECT_GT(system->GetActiveParticleCount(), 0u);
    for (int i = 0; i < 10; ++i) {
        world->Tick(0.05f);
    }
    EXPECT_EQ(system->GetActiveParticleCount(), 0u);
    EXPECT_EQ(system->GetActiveCueInstanceCount(), 0u);

    ParticlePreviewEffectRegistry::Get()->Clear(world->GetRuntimeId(), effectId);
    world.Reset(nullptr);
}
