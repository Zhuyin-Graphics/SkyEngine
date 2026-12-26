//
// Created on 2026/11/26.
//

#include <audio/AudioAssetReflection.h>
#include <audio/AudioBus.h>
#include <audio/AudioClip.h>
#include <audio/AudioClipResource.h>
#include <audio/AudioEngine.h>
#include <audio/AudioListener.h>
#include <audio/AudioRegistry.h>
#include <audio/AudioSource.h>
#include <audio/AudioSystem.h>
#include <audio/AudioWorldHost.h>
#include <audio/components/AudioCueBankComponent.h>
#include <audio/components/AudioSourceComponent.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/serialization/SerializationContext.h>
#include <framework/world/TransformComponent.h>
#include <framework/world/WorldSignal.h>
#include <filesystem>
#include <gtest/gtest.h>

using namespace sky;

namespace {
    struct PlaybackState {
        bool        device              = false;
        bool        releasedAfterDevice = false;
        int         sources             = 0;
        int         positionUpdates     = 0;
        int         playCalls           = 0;
        int         stopCalls           = 0;
        float       lastVolume          = 1.f;
        Vector3     lastPosition        = VEC3_ZERO;
        std::string lastBusName;
    };

    class TestClip final : public AudioClip {
    public:
        bool Load() override { return true; }
        void Unload() override {}
        bool IsLoaded() const override { return true; }
    };

    class TestSource final : public AudioSource {
    public:
        explicit TestSource(PlaybackState &state) : state(state)
        {
            ++state.sources;
        }
        ~TestSource() override
        {
            state.releasedAfterDevice |= !state.device;
            --state.sources;
        }
        void Play() override
        {
            playing = true;
            ++state.playCalls;
        }
        void Pause() override
        {
            playing = false;
        }
        void Stop() override
        {
            if (playing) {
                playing = false;
                ++state.stopCalls;
            }
        }
        bool IsPlaying() const override
        {
            return playing;
        }
        void SetClip(AudioClip *) override
        {
        }
        void SetVolume(float value) override
        {
            state.lastVolume = value;
        }
        void SetPitch(float) override
        {
        }
        void SetLoop(bool) override
        {
        }
        void SetBus(AudioBus *bus) override
        {
            if (bus != nullptr) {
                state.lastBusName = bus->GetName();
            }
        }
        void SetSpatialBlend(float) override
        {
        }
        void SetPosition(const Vector3 &pos) override
        {
            state.lastPosition = pos;
            ++state.positionUpdates;
        }
        void SetVelocity(const Vector3 &) override
        {
        }
        void SetAttenuation(AttenuationModel, float, float) override
        {
        }
        void SetDopplerFactor(float) override
        {
        }

    private:
        PlaybackState &state;
        bool           playing = false;
    };

    class TestEngine final : public AudioEngine {
    public:
        explicit TestEngine(PlaybackState &state) : state(state)
        {
        }

    private:
        bool OnInitDevice() override
        {
            state.device = true;
            return true;
        }
        void OnShutdownDevice() override
        {
            state.device = false;
        }
        AudioBus *CreateBusImpl(const std::string &name) override
        {
            return new AudioBus(name);
        }
        AudioListener *CreateListenerImpl() override
        {
            return nullptr;
        }
        AudioSource *CreateSourceImpl() override
        {
            return new TestSource(state);
        }
        AudioClip *CreateClipImpl(const AudioClipDesc &) override
        {
            return nullptr;
        }
        PlaybackState &state;
    };

    class TestFactory final : public AudioRegistry::Impl {
    public:
        explicit TestFactory(PlaybackState &state) : state(state)
        {
        }
        AudioEngine *CreateAudioEngine() override
        {
            return new TestEngine(state);
        }

    private:
        PlaybackState &state;
        bool           playing = false;
    };
} // namespace

TEST(AudioWorldTest, DrainReleasesAttachedAndOneShotSourcesBeforeDevice)
{
    PlaybackState state;
    auto         *registry = AudioRegistry::Get();
    registry->Register(new TestFactory(state));
    ASSERT_TRUE(registry->CreateEngine());
    AudioWorldHost host;
    WorldPtr       world  = World::CreateWorld();
    auto           system = host.CreateSystem();
    auto          *audio  = system.get();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), system.release());
    auto *component = world->CreateActor()->AddComponent<AudioSourceComponent>();
    ASSERT_NE(component, nullptr);
    ASSERT_NE(component->GetSource(), nullptr);
    ASSERT_NE(audio->Play(nullptr), nullptr);
    EXPECT_EQ(state.sources, 2);
    const int updates = state.positionUpdates;
    world->Tick(0.01f);
    EXPECT_EQ(state.positionUpdates, updates + 1);

    host.Drain();
    EXPECT_EQ(state.sources, 0);
    EXPECT_EQ(component->GetSource(), nullptr);
    EXPECT_EQ(audio->GetEngine(), nullptr);
    EXPECT_EQ(audio->Play(nullptr), nullptr);
    EXPECT_EQ(host.CreateSystem(), nullptr);
    registry->UnRegister();
    component->SetVolume(0.5f);
    world->Tick(0.01f);
    world.Reset(nullptr);
    EXPECT_FALSE(state.releasedAfterDevice);
}

TEST(AudioWorldTest, SilentWorldAcceptsSourceAndDrainsWithoutDevice)
{
    AudioRegistry::Get()->UnRegister();
    AudioWorldHost host;
    WorldPtr       world = World::CreateWorld();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), host.CreateSystem().release());
    auto *component = world->CreateActor()->AddComponent<AudioSourceComponent>();
    ASSERT_NE(component, nullptr);
    EXPECT_EQ(component->GetSource(), nullptr);
    world->Tick(0.01f);
    host.Drain();
    world.Reset(nullptr);
}

TEST(AudioWorldTest, SourceRejectsAttachmentWithoutRequiredWorldSystem)
{
    WorldPtr world = World::CreateWorld();
    auto    *actor = world->CreateActor();
    EXPECT_EQ(actor->AddComponent<AudioSourceComponent>(), nullptr);
    EXPECT_EQ(actor->GetComponent<AudioSourceComponent>(), nullptr);
}

TEST(AudioWorldTest, DestroyingWorldBeforeHostRemovesTrackedSystem)
{
    AudioRegistry::Get()->UnRegister();
    AudioWorldHost host;
    WorldPtr       world = World::CreateWorld();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), host.CreateSystem().release());
    world.Reset(nullptr);
    host.Drain();
    EXPECT_EQ(host.CreateSystem(), nullptr);
}

TEST(AudioWorldTest, ForeignSubsystemUnderAudioNameCannotAcquireSource)
{
    WorldPtr world = World::CreateWorld();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), new IWorldSubSystem());
    EXPECT_EQ(AudioSystem::Find(*world), nullptr);
    auto *actor = world->CreateActor();
    EXPECT_EQ(actor->AddComponent<AudioSourceComponent>(), nullptr);
}

TEST(AudioWorldTest, PlayOnStartDefersUntilSimulationAndDataChangesPushParams)
{
    PlaybackState state;
    auto         *registry = AudioRegistry::Get();
    registry->Register(new TestFactory(state));
    ASSERT_TRUE(registry->CreateEngine());
    AudioWorldHost host;
    WorldPtr       world = World::CreateWorld();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), host.CreateSystem().release());

    auto *source = world->CreateActor()->AddComponent<AudioSourceComponent>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(source->GetSource(), nullptr);
    // In editor/non-simulating worlds, playOnStart must not auto-play on attach.
    EXPECT_EQ(state.playCalls, 0);
    EXPECT_FALSE(source->GetSource()->IsPlaying());

    // Single-source persistent data updates flow through OnDataChanged into the live AudioSource.
    AudioSourceData updated = source->GetData();
    updated.volume          = 0.35f;
    std::string error;
    ASSERT_TRUE(source->ApplyPersistentData(&updated, error, "volume"));
    EXPECT_FLOAT_EQ(state.lastVolume, 0.35f);

    world->StartSimulation();
    EXPECT_EQ(state.playCalls, 1);
    EXPECT_TRUE(source->GetSource()->IsPlaying());

    // Components attached while simulating auto-start immediately.
    auto *runtimeSource = world->CreateActor()->AddComponent<AudioSourceComponent>();
    ASSERT_NE(runtimeSource, nullptr);
    EXPECT_EQ(state.playCalls, 2);
    EXPECT_TRUE(runtimeSource->GetSource()->IsPlaying());

    world->StopSimulation();
    EXPECT_EQ(state.stopCalls, 2);
    EXPECT_FALSE(source->GetSource()->IsPlaying());
    EXPECT_FALSE(runtimeSource->GetSource()->IsPlaying());

    host.Drain();
    registry->UnRegister();
    world.Reset(nullptr);
}

TEST(AudioWorldTest, CueBankHandlesWorldSignalOneShotStateTrackingChildListenerAndReclaim)
{
    PlaybackState state;
    auto         *registry = AudioRegistry::Get();
    registry->Register(new TestFactory(state));
    ASSERT_TRUE(registry->CreateEngine());
    AudioWorldHost host;
    WorldPtr       world  = World::CreateWorld();
    auto           system = host.CreateSystem();
    auto          *audio  = system.get();
    EXPECT_EQ(audio->GetTickSchedule().group, Name("Presentation"));
    world->AddSubSystem(Name(AudioSystem::NAME.data()), system.release());

    // Verify AudioSystem::Play sets 3D position + bus and Tick reclaims stopped one-shots.
    AudioPlaybackDesc oneShotDesc;
    oneShotDesc.position = Vector3{3.f, 4.f, 5.f};
    oneShotDesc.bus      = audio::SFX_BUS;
    auto *oneShot        = audio->Play(nullptr, oneShotDesc);
    ASSERT_NE(oneShot, nullptr);
    EXPECT_FLOAT_EQ(state.lastPosition.x, 3.f);
    EXPECT_EQ(state.lastBusName, audio::SFX_BUS);
    EXPECT_EQ(audio->GetActiveOneShotCount(), 1u);
    oneShot->Stop();
    world->Tick(0.016f);
    EXPECT_EQ(audio->GetActiveOneShotCount(), 0u);

    // Hero actor listens to its own footstep & sustained fire_loop; child Sword listens to parent hero swing.
    Actor *hero  = world->CreateActor("Hero");
    Actor *sword = world->CreateActor("Sword");
    sword->SetParent(hero);

    const Uuid testClipId = Uuid::Create();
    audio->RegisterRuntimeClip(testClipId, CounterPtr<AudioClip>(new TestClip()));

    auto *heroCues = hero->AddComponent<AudioCueBankComponent>();
    ASSERT_NE(heroCues, nullptr);
    AudioCueEntry stepCue;
    stepCue.signalTag       = "sfx.footstep";
    stepCue.clip            = TaggedAssetRef<"AudioClip">(testClipId);
    stepCue.cooldownSeconds = 0.2f;
    stepCue.maxConcurrent   = 2u;
    stepCue.volume          = 0.8f;

    AudioCueEntry fireLoopCue;
    fireLoopCue.signalTag              = "sfx.fire_loop";
    fireLoopCue.clip                   = TaggedAssetRef<"AudioClip">(testClipId);
    fireLoopCue.loop                   = true;
    fireLoopCue.volume                 = 1.f;
    fireLoopCue.followStateTransform   = true;
    fireLoopCue.stopOnStateEnd         = true;
    fireLoopCue.scaleVolumeByIntensity = true;

    AudioCueEntry unassignedCue;
    unassignedCue.signalTag = "sfx.unassigned";
    heroCues->SetCues({stepCue, fireLoopCue, unassignedCue});

    auto *swordCues = sword->AddComponent<AudioCueBankComponent>();
    ASSERT_NE(swordCues, nullptr);
    swordCues->SetListenSelf(false);
    swordCues->SetListenParentActor(true);
    AudioCueEntry swingCue;
    swingCue.signalTag = "weapon.swing";
    swingCue.clip      = TaggedAssetRef<"AudioClip">(testClipId);
    swingCue.volume    = 0.9f;
    swordCues->SetCues({swingCue});

    world->StartSimulation();

    // Unassigned (empty clip UUID) cue must be skipped without allocating a voice.
    WorldSignal emptySig;
    emptySig.actor = hero->GetUuid();
    emptySig.name  = Name("sfx.unassigned");
    EXPECT_TRUE(world->DispatchSignal(emptySig));
    EXPECT_EQ(audio->GetActiveOneShotCount(), 0u);

    // Instant cue with cooldown: second immediate trigger is suppressed; after 0.25s it fires.
    Transform stepTr;
    stepTr.translation = Vector3{1.f, 0.f, 2.f};
    WorldSignal stepSig;
    stepSig.actor  = hero->GetUuid();
    stepSig.source = Name("Animation");
    stepSig.name   = Name("sfx.footstep");
    stepSig.Set(Name("transform"), stepTr);
    EXPECT_TRUE(world->DispatchSignal(stepSig));
    EXPECT_EQ(audio->GetActiveOneShotCount(), 1u);
    EXPECT_FLOAT_EQ(state.lastPosition.z, 2.f);

    EXPECT_TRUE(world->DispatchSignal(stepSig));
    EXPECT_EQ(audio->GetActiveOneShotCount(), 1u); // Suppressed by 0.2s cooldown.

    world->Tick(0.25f);
    EXPECT_TRUE(world->DispatchSignal(stepSig));
    EXPECT_EQ(audio->GetActiveOneShotCount(), 2u);

    // Child weapon listens to parent Hero's "weapon.swing" signal without Animation<->Audio coupling.
    Transform swingTr;
    swingTr.translation = Vector3{7.f, 2.f, 0.f};
    WorldSignal swingSig;
    swingSig.actor  = hero->GetUuid();
    swingSig.source = Name("Animation");
    swingSig.name   = Name("weapon.swing");
    swingSig.Set(Name("transform"), swingTr);
    EXPECT_TRUE(world->DispatchSignal(swingSig));
    EXPECT_EQ(audio->GetActiveOneShotCount(), 3u);
    EXPECT_FLOAT_EQ(state.lastPosition.x, 7.f);

    // Sustained StateBegin -> StateTick (tracks position + intensity) -> StateEnd (stops & releases voice).
    const Uuid stateId = Uuid::Create();
    Transform  fireTr;
    fireTr.translation = Vector3{2.f, 1.f, 0.f};
    WorldSignal fireSig;
    fireSig.actor  = hero->GetUuid();
    fireSig.source = Name("Particle");
    fireSig.name   = Name("sfx.fire_loop");
    fireSig.Set(Name("phase"), Name("StateBegin"))
        .Set(Name("stateId"), stateId)
        .Set(Name("intensity"), 0.5f)
        .Set(Name("transform"), fireTr);
    EXPECT_TRUE(world->DispatchSignal(fireSig));
    EXPECT_EQ(audio->GetActiveStateVoiceCount(), 1u);
    EXPECT_FLOAT_EQ(state.lastVolume, 0.5f);

    fireTr.translation = Vector3{9.f, 3.f, 1.f};
    fireSig.Set(Name("phase"), Name("StateTick"))
        .Set(Name("intensity"), 0.9f)
        .Set(Name("transform"), fireTr);
    EXPECT_TRUE(world->DispatchSignal(fireSig));
    EXPECT_FLOAT_EQ(state.lastPosition.x, 9.f);
    EXPECT_FLOAT_EQ(state.lastVolume, 0.9f);

    fireSig.Set(Name("phase"), Name("StateEnd"))
        .Set(Name("endReason"), Name("Interrupted"));
    EXPECT_TRUE(world->DispatchSignal(fireSig));
    EXPECT_EQ(audio->GetActiveStateVoiceCount(), 0u);

    // Asset reference discovery finds AudioClip UUIDs in AudioCueBankData.
    AudioCueBankData bankData;
    AudioCueEntry    refEntry;
    refEntry.signalTag = "sfx.ref";
    refEntry.clip      = TaggedAssetRef<"AudioClip">(Uuid::Create());
    bankData.cues.push_back(refEntry);
    std::vector<ComponentAssetReference> refs;
    CollectPersistentAssetReferences(TypeInfoObj<AudioCueBankData>::Get()->RtInfo(), &bankData, refs);
    ASSERT_EQ(refs.size(), 1u);
    EXPECT_EQ(refs[0].uuid, refEntry.clip.GetId());
    EXPECT_EQ(refs[0].type, AssetTraits<AudioClip>::ASSET_TYPE);

    host.Drain();
    registry->UnRegister();
    world.Reset(nullptr);
}

TEST(AudioWorldTest, SingleShotInMemoryReleasesBulkWhileStreamingPreservesBulk)
{
    class ClipCapableEngine final : public AudioEngine {
    public:
        bool           OnInitDevice() override { return true; }
        void           OnShutdownDevice() override {}
        AudioBus      *CreateBusImpl(const std::string &name) override { return new AudioBus(name); }
        AudioListener *CreateListenerImpl() override { return nullptr; }
        AudioSource   *CreateSourceImpl() override { return nullptr; }
        AudioClip     *CreateClipImpl(const AudioClipDesc &) override { return new TestClip(); }
    };
    class ClipCapableFactory final : public AudioRegistry::Impl {
    public:
        AudioEngine *CreateAudioEngine() override { return new ClipCapableEngine(); }
    };

    auto *registry = AudioRegistry::Get();
    registry->Register(new ClipCapableFactory());
    ASSERT_TRUE(registry->CreateEngine());

    const auto root = std::filesystem::temp_directory_path() / ("sky_audio_release_bulk_" + Uuid::Create().ToString());
    std::filesystem::remove_all(root);
    NativeFileSystemPtr fs  = new NativeFileSystem(FilePath(root.string()));
    auto               *mgr = AssetManager::Get();
    ASSERT_TRUE(mgr->ResetRuntimeState());
    mgr->AddAssetProductBundle(new AssetProductBundle(fs, "audiobulk"));

    const auto saveAndCheck = [&](AudioLoadMode mode, bool expectHasBulkAfter) {
        const Uuid           id = Uuid::Create();
        std::vector<uint8_t> encoded(128, 0x33u);
        auto                 build = std::static_pointer_cast<Asset<AudioClip>>(
            mgr->CreateBuildAsset(id, Name(AssetTraits<AudioClip>::ASSET_TYPE.data())));
        ASSERT_NE(build, nullptr);
        build->Data().desc.source   = "test.ogg";
        build->Data().desc.loadMode = mode;
        build->Data().encodedOffset = 0;
        build->Data().encodedSize   = encoded.size();
        build->AddBulk(encoded.data(), encoded.size());
        ASSERT_TRUE(mgr->SaveAsset(build, "audiobulk"));

        auto loaded = mgr->LoadAsset<AudioClip>(id, AssetLoadPolicy::ProductsOnly);
        ASSERT_NE(loaded, nullptr);
        loaded->BlockUntilLoaded();
        ASSERT_TRUE(loaded->IsLoaded());
        EXPECT_TRUE(loaded->HasBulk());

        auto clip = CreateAudioClipFromAsset(loaded);
        ASSERT_NE(clip, nullptr);
        EXPECT_EQ(loaded->HasBulk(), expectHasBulkAfter);
    };

    saveAndCheck(AudioLoadMode::InMemory, false);
    saveAndCheck(AudioLoadMode::Streaming, true);

    AssetExecutor::Get()->WaitForAll();
    ASSERT_TRUE(mgr->ResetRuntimeState());
    registry->UnRegister();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}
