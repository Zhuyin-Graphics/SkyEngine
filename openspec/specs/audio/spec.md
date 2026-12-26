# audio Specification

## Purpose

Define SkyEngine's engine-owned audio subsystem (`engine/audio/{core,assets,adaptor}`) and optional miniaudio backend/builder plugin (`plugins/audio`): Core-only playback, bus-graph, spatialization, and null-safe `AudioRegistry` contracts (`Audio`), device-independent clip/component assets with sole metadata ownership (`Audio.Assets.Static` / `Audio.Metadata`), World-scoped playback sessions that drain before device shutdown (`Audio.World.Static` / `Audio.World`), and isolated single-TU miniaudio device (`AudioModule`) and offline decoder (`SkyAudio.Builder`) targets gated by `SKY_BUILD_AUDIO`.
## Requirements
### Requirement: Core-Only Audio Contracts, Bus Graph & Thread-Safe Playback

`engine/audio/core` (`Audio`, STATIC, linking only `Core`) SHALL define backend-neutral `AudioEngine`, `AudioClip`, `AudioSource` (`Play`/`Pause`/`Stop`, `IsPlaying`, volume, pitch, loop, bus assignment, `[0, 1]` spatial blend where `0` is 2D and `1` is 3D, min/max distance attenuation curves, and optional doppler factor disabled by default), `AudioListener`, hierarchical `AudioBus` nodes rooted at the master bus (multiplicative gain down the chain; zero mutes the subtree), and cross-DLL `Singleton<AudioRegistry>` (`AudioRegistry::Impl`). No `Framework`, asset, World, or backend headers SHALL leak into `engine/audio/core`. Public main-thread controls SHALL be thread-safe against the audio callback, clip decoding/loading SHALL never run on the audio callback, and with no registered backend `AudioRegistry` SHALL degrade silently (`CreateEngine()` returns `false`; `GetEngine`, `CreateSource`, and `CreateClip` return null).

#### Scenario: Spatialized 3D sources, bus hierarchy, and null-backend degradation

- **WHEN** 3D sources route through named child buses under master with spatial blend, distance attenuation, and optional doppler, or when `AudioRegistry` is invoked without a registered backend
- **THEN** bus gain multiplies down the hierarchy (muting subtrees at zero), listener/source movement updates panning, attenuation, and pitch thread-safely without blocking the audio callback, and unregistered `AudioRegistry` calls return `false`/null silently without crashing

### Requirement: Independent Audio Assets, Load Modes & Sole Metadata Ownership

`engine/audio/assets` (`Audio.Assets.Static`, linking only `Audio` and `Framework`) SHALL own versioned `AudioClipData` (`magic = 0x43445541` `"AUDC"`, `version = 1`, storing `AudioClipDesc` — duration, channel count, sample rate, `InMemory` vs on-demand `Streaming` load mode, default bus, loop default — plus `encodedOffset` and `encodedSize` Bulk slice descriptors in the `SPRD v3` header, retiring unversioned inline audio headers), `AudioSourceData`, `AudioListenerData`, and asset resolution across development loose files and packaged bundles, while `Audio.Metadata` SHALL be the sole process-wide reflection and `AudioClip` asset handler owner (validating Bulk slice bounds via `ValidateProductBulk` and reusable across session restarts without duplicate reflection). `SkyAudio.Builder` SHALL write raw encoded audio bytes exclusively to `SPRD v3` Bulk via `AssetBase::AddBulk`, `CreateAudioClipFromAsset` SHALL guard `asset->IsLoaded()` and read encoded audio bytes on demand via `AssetBase::ReadBulk`, and `AudioClip` payloads SHALL remain device-independent so cached clips safely outlive device shutdown.

#### Scenario: AUDC v1 header + Bulk split cooks and plays without inline header bloat

- **WHEN** `SkyAudio.Builder` cooks a WAV/MP3/FLAC/OGG clip, `Audio.Metadata` reloads the `SPRD v3` header, and `CreateAudioClipFromAsset` initializes a backend clip
- **THEN** the `SPRD v3` header contains only compact `AUDC v1` metadata and slice bounds while raw audio bytes reside solely in Bulk, `ValidateProductBulk` rejects out-of-range slices, `CreateAudioClipFromAsset` reads encoded bytes via `ReadBulk`, and unversioned legacy audio products are rejected

### Requirement: World Audio Session & Pre-Shutdown Playback Teardown

`engine/audio/adaptor` (`Audio.World.Static` / `Audio.World`) SHALL own runtime asset-to-playback conversion (`audio/AudioClipResource.h`), `AudioSystem` (`IWorldSubSystem`, `NAME = "Audio"`, supporting configless registration in layered worlds), `AudioWorldHost`, and reflected `AudioSourceComponent`/`AudioListenerComponent` requiring an enabled `Audio` subsystem on the World. `AudioSystem` SHALL update listener and 3D source transforms each tick (persisting 3D position onto the backend source before `Play` and treating 3D sources as non-spatialized when no listener is attached), and SHALL stop and release all device-bound playback sources before device shutdown or session teardown.

#### Scenario: World audio session drains playback before device shutdown

- **WHEN** actors with `AudioSourceComponent` and `AudioListenerComponent` tick in a World with `Audio` enabled and the `Audio.World` session later stops before `AudioEngine::Shutdown`
- **THEN** source and listener transforms track actor movement each tick, attachment fails explicitly on Worlds lacking the `Audio` subsystem, and session teardown drains all device-bound sources so subsequent operations remain silent without dangling engine references

### Requirement: Isolated miniaudio Device Backend & Offline Builder Plugin

`plugins/audio` (gated by `SKY_BUILD_AUDIO`, consuming header-only `3rdParty::miniaudio` via `cmake/thirdparty/Findminiaudio.cmake`) SHALL confine miniaudio privately to two single-TU owners without exporting miniaudio include paths: `AudioBackend.Static` / `AudioModule` (platform API selection across WASAPI/DirectSound, CoreAudio, ALSA/PulseAudio, and AAudio/OpenSL ES; WAV/MP3/FLAC/OGG Vorbis decoding; mixer sound groups; 3D spatialization; non-fatal device loss; symmetric `AudioRegistry` registration without reflecting shared metadata) and development `AudioBuilder.Static` / `SkyAudio.Builder` (decoder-only TU with device I/O disabled and internal linkage so static hosts avoid symbol collisions, explicitly requiring an active `Audio.Metadata` session without linking `Audio.World` or `AudioModule`, registering reflected `"audio"` `AudioCookSettings` — `defaultLoadMode`, `defaultBus`, `loop` — validated against `AudioLoadMode::END` and applied from `configs/cook_targets.jsonc` / per-asset overrides during cook, and rejecting unsupported source formats). Game and editor module manifests SHALL select `Audio.Metadata` and `Audio.World` ordered after optional `AudioModule`, while offline cook selects `Audio.Metadata` and `SkyAudio.Builder`.

#### Scenario: Offline format cook applies reflected AudioCookSettings without device dependency

- **WHEN** `SkyAudio.Builder` cooks valid WAV, MP3, FLAC, or OGG Vorbis inputs with target/per-asset `"audio"` settings (e.g. `defaultLoadMode = Streaming`, `defaultBus = "music"`, `loop = true`) with only `Audio.Metadata` active, or rejects an unsupported extension or invalid load mode
- **THEN** supported inputs emit readable `AUDC v1` + Bulk `AudioClip` products carrying the resolved load mode, bus, loop flag, sample rate, channel count, and duration without creating a backend or device, invalid settings/formats fail explicitly, and static linkage produces no duplicate miniaudio external symbols

### Requirement: Presentation-Phase Spatial Playback, One-Shot Reclamation & WorldSignal AudioCueBank

`AudioSystem` SHALL schedule in group `"Presentation"` running after `"Pose"` and `"Effect"` via `GetTickSchedule()` so socket-attached `AudioSourceComponent` transforms synchronize on the same frame as `Animation` and `Particle`. `AudioPlaybackDesc` SHALL carry `position`, `velocity`, and `bus`, and `AudioSystem::Play` SHALL apply bus routing and 3D spatial coordinates while reclaiming finished non-looping sources automatically during `Tick`. `Audio.Metadata` and `Audio.World` SHALL provide reflected `AudioCueBankComponent` (`AudioCueBankData` with `AudioCueEntry::clip` typed as `TaggedAssetRef<"AudioClip">`) subscribing to `WorldSignalEvent` with zero compile/link dependency on `Animation` or `Particle`, supporting own-actor and parent/explicit-actor matching (`listenSelf`, `listenParentActor`, `listenActor`), cooldowns, concurrency limits, volume/pitch variance, intensity scaling, 3D one-shot triggers (using `"transform"` param or falling back to actor transform), and position/velocity-tracked voices across `"StateBegin"`/`"StateTick"`/`"StateEnd"`.

#### Scenario: WorldSignal drives spatial audio cues and tracks state movement without cross-module coupling

- **WHEN** an actor (or child actor with `listenParentActor = true`) carries `AudioCueBankComponent` mapping `"sfx.swing"` and `"sfx.fire_loop"` to `AudioClip` assets and matching instant or `"StateBegin"`/`"StateTick"`/`"StateEnd"` `WorldSignal`s arrive
- **THEN** `AudioSystem` plays spatialized audio at the signal's `"transform"` translation (or actor fallback) on the configured bus honoring cooldowns and `maxConcurrent`, tracks voice position/intensity across `"StateTick"`, stops tracked voices on `"StateEnd"` when configured, and reclaims finished one-shot sources on subsequent ticks

