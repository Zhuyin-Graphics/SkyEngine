//
// Created on 2026/12/29.
//

#include "CoreTestHelpers.h"

#include <audio/AudioBus.h>
#include <audio/AudioClip.h>
#include <audio/AudioClipAsset.h>
#include <audio/AudioEngine.h>
#include <audio/AudioListener.h>
#include <audio/AudioRegistry.h>
#include <audio/AudioSource.h>
#include <audio/AudioSystem.h>
#include <audio/AudioWorldHost.h>
#include <audio/components/AudioCueBankComponent.h>
#include <audio/components/AudioSourceComponent.h>
#include <core/file/FileSystem.h>
#include <core/name/Name.h>
#include <core/util/Uuid.h>
#include <framework/asset/AssetExecutor.h>
#include <framework/asset/AssetManager.h>
#include <framework/asset/AssetProductBundle.h>
#include <framework/asset/BulkIoService.h>
#include <framework/world/World.h>
#include <framework/world/WorldSignal.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace sky;

namespace {

    struct HotReloadPlaybackState {
        bool     deviceActive          = false;
        uint32_t liveSources           = 0u;
        uint32_t totalSetClipCalls     = 0u;
        float    lastBoundClipDuration = 0.f;
    };

    class HotReloadTestClip final : public AudioClip {
    public:
        explicit HotReloadTestClip(const AudioClipDesc &inDesc)
        {
            SetDesc(inDesc);
        }

        bool Load() override
        {
            loaded = true;
            return true;
        }

        void Unload() override
        {
            loaded = false;
        }

        bool IsLoaded() const override
        {
            return loaded;
        }

    private:
        bool loaded = false;
    };

    class HotReloadTestSource final : public AudioSource {
    public:
        explicit HotReloadTestSource(HotReloadPlaybackState &inState)
            : state(inState)
        {
            ++state.liveSources;
        }

        ~HotReloadTestSource() override
        {
            --state.liveSources;
        }

        void Play() override
        {
            playing = true;
        }

        void Pause() override
        {
            playing = false;
        }

        void Stop() override
        {
            playing = false;
        }

        bool IsPlaying() const override
        {
            return playing;
        }

        void SetClip(AudioClip *inClip) override
        {
            boundClip = inClip;
            ++setClipCalls;
            ++state.totalSetClipCalls;
            if (inClip != nullptr) {
                state.lastBoundClipDuration = inClip->GetDuration();
            }
        }

        void SetVolume(float value) override
        {
            volume = value;
        }

        void SetPitch(float) override
        {
        }

        void SetLoop(bool value) override
        {
            looping = value;
        }

        void SetBus(AudioBus *) override
        {
        }

        void SetSpatialBlend(float) override
        {
        }

        void SetPosition(const Vector3 &pos) override
        {
            position = pos;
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

        AudioClip *GetBoundClip() const noexcept
        {
            return boundClip;
        }

        uint32_t GetSetClipCallCount() const noexcept
        {
            return setClipCalls;
        }

    private:
        HotReloadPlaybackState &state;
        AudioClip              *boundClip    = nullptr;
        uint32_t                setClipCalls = 0u;
        float                   volume       = 1.f;
        Vector3                 position     = VEC3_ZERO;
        bool                    playing      = false;
        bool                    looping      = false;
    };

    class HotReloadTestEngine final : public AudioEngine {
    public:
        explicit HotReloadTestEngine(HotReloadPlaybackState &inState)
            : state(inState)
        {
        }

    protected:
        bool OnInitDevice() override
        {
            state.deviceActive = true;
            return true;
        }

        void OnShutdownDevice() override
        {
            state.deviceActive = false;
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
            return new HotReloadTestSource(state);
        }

        AudioClip *CreateClipImpl(const AudioClipDesc &inDesc) override
        {
            return new HotReloadTestClip(inDesc);
        }

    private:
        HotReloadPlaybackState &state;
    };

    class HotReloadTestFactory final : public AudioRegistry::Impl {
    public:
        explicit HotReloadTestFactory(HotReloadPlaybackState &inState)
            : state(inState)
        {
        }

        AudioEngine *CreateAudioEngine() override
        {
            return new HotReloadTestEngine(state);
        }

    private:
        HotReloadPlaybackState &state;
    };

    void AppendLe16(std::vector<uint8_t> &buf, uint16_t val)
    {
        buf.push_back(static_cast<uint8_t>(val & 0xFFu));
        buf.push_back(static_cast<uint8_t>((val >> 8u) & 0xFFu));
    }

    void AppendLe32(std::vector<uint8_t> &buf, uint32_t val)
    {
        buf.push_back(static_cast<uint8_t>(val & 0xFFu));
        buf.push_back(static_cast<uint8_t>((val >> 8u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((val >> 16u) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((val >> 24u) & 0xFFu));
    }

    std::vector<uint8_t> MakeMono16BitPcmWav(uint32_t sampleRate, float durationSeconds, int16_t sampleAmplitude)
    {
        const auto     frameCount = static_cast<uint32_t>(std::lround(durationSeconds * static_cast<float>(sampleRate)));
        const uint32_t pcmBytes   = frameCount * sizeof(int16_t);
        const uint32_t riffSize   = 36u + pcmBytes;

        std::vector<uint8_t> wav;
        wav.reserve(44u + pcmBytes);
        wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
        AppendLe32(wav, riffSize);
        wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
        wav.insert(wav.end(), {'f', 'm', 't', ' '});
        AppendLe32(wav, 16u);
        AppendLe16(wav, 1u);
        AppendLe16(wav, 1u);
        AppendLe32(wav, sampleRate);
        AppendLe32(wav, sampleRate * sizeof(int16_t));
        AppendLe16(wav, sizeof(int16_t));
        AppendLe16(wav, 16u);
        wav.insert(wav.end(), {'d', 'a', 't', 'a'});
        AppendLe32(wav, pcmBytes);

        for (uint32_t i = 0u; i < frameCount; ++i) {
            const int16_t sample = (i % 32u) < 16u ? sampleAmplitude : static_cast<int16_t>(-sampleAmplitude);
            AppendLe16(wav, static_cast<uint16_t>(sample));
        }
        return wav;
    }

    class Round2AudioHotReloadBlindTest : public ::testing::Test {
    protected:
        void SetUp() override
        {
            AssetExecutor::Get()->WaitForAll();
            ASSERT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
            AudioRegistry::Get()->Register(new HotReloadTestFactory(playback));
            ASSERT_TRUE(AudioRegistry::Get()->CreateEngine());
        }

        void TearDown() override
        {
            if (host) {
                host->Drain();
                host.reset();
            }
            world.Reset(nullptr);
            AssetExecutor::Get()->WaitForAll();
            EXPECT_TRUE(AssetManager::Get()->ResetRuntimeState());
            BulkIoService::Get()->EvictAllHandles();
            AudioRegistry::Get()->UnRegister();
            tempDir.reset();
        }

        std::string MountTempBundle(std::string_view prefix)
        {
            tempDir.emplace(prefix);
            const std::string bundleKey = std::string(prefix) + "-" + Uuid::Create().ToString();
            const auto        bundleFs  = NativeFileSystem::Create(FilePath(tempDir->root / bundleKey));
            AssetManager::Get()->MountOrReplaceProductBundle(bundleFs, bundleKey);
            return bundleKey;
        }

        bool SaveMonoPcmClipProduct(const std::string &bundleKey,
                                    const Uuid        &clipId,
                                    float              durationSeconds,
                                    AudioLoadMode      loadMode       = AudioLoadMode::InMemory,
                                    int16_t            sampleAmp      = 4000,
                                    size_t            *outEncodedSize = nullptr)
        {
            constexpr uint32_t sampleRate = 8000u;
            const auto         wavBytes   = MakeMono16BitPcmWav(sampleRate, durationSeconds, sampleAmp);

            auto      *manager   = AssetManager::Get();
            const auto rawBuild  = manager->CreateBuildAsset(clipId, Name(AssetTraits<AudioClip>::ASSET_TYPE.data()));
            const auto clipBuild = std::static_pointer_cast<Asset<AudioClip>>(rawBuild);
            if (!clipBuild) {
                return false;
            }
            auto &clipData              = clipBuild->Data();
            clipData.desc.source        = "tone.wav";
            clipData.desc.loadMode      = loadMode;
            clipData.desc.defaultBus    = audio::SFX_BUS;
            clipData.desc.loop          = false;
            clipData.desc.duration      = durationSeconds;
            clipData.desc.channels      = 1u;
            clipData.desc.sampleRate    = sampleRate;
            clipData.encodedOffset      = 0u;
            clipData.encodedSize        = wavBytes.size();
            clipBuild->AddBulk(wavBytes.data(), wavBytes.size());

            if (outEncodedSize != nullptr) {
                *outEncodedSize = wavBytes.size();
            }
            return static_cast<bool>(manager->SaveAsset(clipBuild, bundleKey));
        }

        void PumpAudioWorld(uint32_t ticks = 8u)
        {
            for (uint32_t i = 0u; i < ticks; ++i) {
                AssetExecutor::Get()->WaitForAll();
                if (world) {
                    world->Tick(0.016f);
                }
                AssetExecutor::Get()->WaitForAll();
            }
        }

        HotReloadPlaybackState                 playback;
        std::unique_ptr<AudioWorldHost>        host;
        WorldPtr                               world;
        std::optional<sky_test::ScopedTempDir> tempDir;
    };

} // namespace

TEST_F(Round2AudioHotReloadBlindTest, AudioSourceComponentAndAudioCueBankComponentHotReloadRepublishedClip)
{
    const std::string bundleKey   = MountTempBundle("sky_round2_audio_hotreload");
    const Uuid        clipId      = Uuid::Create();
    const Uuid        unrelatedId = Uuid::Create();

    size_t v1Bytes = 0u;
    size_t v2Bytes = 0u;
    ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, clipId, 0.25f, AudioLoadMode::InMemory, 3200, &v1Bytes));
    ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, unrelatedId, 1.25f, AudioLoadMode::InMemory, 1600));

    host  = std::make_unique<AudioWorldHost>();
    world = World::CreateWorld();
    auto       audioSys = host->CreateSystem();
    const auto *audioPtr = audioSys.get();
    ASSERT_NE(audioPtr, nullptr);
    world->AddSubSystem(Name(AudioSystem::NAME.data()), audioSys.release());

    Actor *actor   = world->CreateActor("AudioHotReloadActor");
    auto  *srcComp = actor->AddComponent<AudioSourceComponent>();
    ASSERT_NE(srcComp, nullptr);
    srcComp->SetClip(clipId);

    auto *cueComp = actor->AddComponent<AudioCueBankComponent>();
    ASSERT_NE(cueComp, nullptr);
    AudioCueEntry cueEntry;
    cueEntry.signalTag = "sfx.hot_ping";
    cueEntry.clip      = TaggedAssetRef<"AudioClip">(clipId);
    cueEntry.volume    = 0.9f;
    cueComp->SetCues({cueEntry});

    PumpAudioWorld();

    ASSERT_NE(srcComp->GetClipResource(), nullptr);
    EXPECT_LT(std::abs(srcComp->GetClipResource()->GetDuration() - 0.25f), 1e-3f);
    EXPECT_EQ(srcComp->GetClipResource()->GetEncodedData().size(), v1Bytes);

    const auto *mockSource = static_cast<const HotReloadTestSource *>(srcComp->GetSource());
    ASSERT_NE(mockSource, nullptr);
    ASSERT_NE(mockSource->GetBoundClip(), nullptr);
    EXPECT_LT(std::abs(mockSource->GetBoundClip()->GetDuration() - 0.25f), 1e-3f);

    const auto *loadedCueV1 = cueComp->FindLoadedClip(clipId);
    ASSERT_NE(loadedCueV1, nullptr);
    EXPECT_LT(std::abs(loadedCueV1->GetDuration() - 0.25f), 1e-3f);
    EXPECT_EQ(loadedCueV1->GetEncodedData().size(), v1Bytes);

    // Republishing an unrelated AudioClip UUID must not re-bind or disturb clipId on either component.
    const uint32_t setClipCountAfterV1 = mockSource->GetSetClipCallCount();
    ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, unrelatedId, 1.75f, AudioLoadMode::InMemory, 2200));
    PumpAudioWorld();
    EXPECT_EQ(mockSource->GetSetClipCallCount(), setClipCountAfterV1);
    ASSERT_NE(srcComp->GetClipResource(), nullptr);
    EXPECT_LT(std::abs(srcComp->GetClipResource()->GetDuration() - 0.25f), 1e-3f);
    ASSERT_NE(cueComp->FindLoadedClip(clipId), nullptr);
    EXPECT_LT(std::abs(cueComp->FindLoadedClip(clipId)->GetDuration() - 0.25f), 1e-3f);

    // Republish v2 (0.75s mono 16-bit PCM) under the exact same clipId and pump World::Tick.
    ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, clipId, 0.75f, AudioLoadMode::InMemory, 6400, &v2Bytes));
    ASSERT_GT(v2Bytes, v1Bytes);
    PumpAudioWorld();

    ASSERT_NE(srcComp->GetClipResource(), nullptr);
    EXPECT_LT(std::abs(srcComp->GetClipResource()->GetDuration() - 0.75f), 1e-3f);
    EXPECT_EQ(srcComp->GetClipResource()->GetEncodedData().size(), v2Bytes);

    ASSERT_NE(mockSource->GetBoundClip(), nullptr);
    EXPECT_GT(mockSource->GetSetClipCallCount(), setClipCountAfterV1);
    EXPECT_LT(std::abs(mockSource->GetBoundClip()->GetDuration() - 0.75f), 1e-3f);
    EXPECT_EQ(mockSource->GetBoundClip()->GetEncodedData().size(), v2Bytes);

    const auto *loadedCueV2 = cueComp->FindLoadedClip(clipId);
    ASSERT_NE(loadedCueV2, nullptr);
    EXPECT_LT(std::abs(loadedCueV2->GetDuration() - 0.75f), 1e-3f);
    EXPECT_EQ(loadedCueV2->GetEncodedData().size(), v2Bytes);

    // Dispatching the cue signal in simulation must play a one-shot bound to the hot-reloaded v2 clip.
    world->StartSimulation();
    playback.lastBoundClipDuration = 0.f;
    WorldSignal ping;
    ping.actor  = actor->GetUuid();
    ping.source = Name("Test");
    ping.name   = Name("sfx.hot_ping");
    EXPECT_TRUE(world->DispatchSignal(ping));
    EXPECT_EQ(audioPtr->GetActiveOneShotCount(), 1u);
    EXPECT_LT(std::abs(playback.lastBoundClipDuration - 0.75f), 1e-3f);
}

TEST_F(Round2AudioHotReloadBlindTest, StreamingAndMultiRevisionClipUpdatesConvergeDuringActiveSimulation)
{
    const std::string bundleKey    = MountTempBundle("sky_round2_audio_stream_hotreload");
    const Uuid        streamClipId = Uuid::Create();

    ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, streamClipId, 0.25f, AudioLoadMode::Streaming, 3000));

    host  = std::make_unique<AudioWorldHost>();
    world = World::CreateWorld();
    world->AddSubSystem(Name(AudioSystem::NAME.data()), host->CreateSystem().release());

    Actor *actor   = world->CreateActor("StreamingHotReloadActor");
    auto  *srcComp = actor->AddComponent<AudioSourceComponent>();
    ASSERT_NE(srcComp, nullptr);
    srcComp->SetLoop(true);
    srcComp->SetPlayOnStart(true);
    srcComp->SetClip(streamClipId);

    auto *cueComp = actor->AddComponent<AudioCueBankComponent>();
    ASSERT_NE(cueComp, nullptr);
    AudioCueEntry entry;
    entry.signalTag = "sfx.stream_cue";
    entry.clip      = TaggedAssetRef<"AudioClip">(streamClipId);
    cueComp->SetCues({entry});

    world->StartSimulation();
    PumpAudioWorld();

    const auto *mockSource = static_cast<const HotReloadTestSource *>(srcComp->GetSource());
    ASSERT_NE(mockSource, nullptr);
    ASSERT_NE(mockSource->GetBoundClip(), nullptr);
    EXPECT_LT(std::abs(mockSource->GetBoundClip()->GetDuration() - 0.25f), 1e-3f);
    ASSERT_NE(cueComp->FindLoadedClip(streamClipId), nullptr);
    EXPECT_LT(std::abs(cueComp->FindLoadedClip(streamClipId)->GetDuration() - 0.25f), 1e-3f);

    // Hot-reload v2 (0.75s) -> v3 (0.50s) consecutively while simulating.
    for (const float nextDuration : {0.75f, 0.50f}) {
        ASSERT_TRUE(SaveMonoPcmClipProduct(bundleKey, streamClipId, nextDuration, AudioLoadMode::Streaming, 4500));
        PumpAudioWorld();

        ASSERT_NE(srcComp->GetClipResource(), nullptr);
        EXPECT_LT(std::abs(srcComp->GetClipResource()->GetDuration() - nextDuration), 1e-3f);
        ASSERT_NE(mockSource->GetBoundClip(), nullptr);
        EXPECT_LT(std::abs(mockSource->GetBoundClip()->GetDuration() - nextDuration), 1e-3f);
        ASSERT_NE(cueComp->FindLoadedClip(streamClipId), nullptr);
        EXPECT_LT(std::abs(cueComp->FindLoadedClip(streamClipId)->GetDuration() - nextDuration), 1e-3f);
    }
}
