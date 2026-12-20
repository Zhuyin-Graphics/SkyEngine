## 1. Framework WorldSignal & Deterministic Subsystem Phases

- [x] 1.1 Add `WorldSignal.h` (`WorldSignalPhase`, `WorldSignalEndReason`, `WorldSignal`, `IWorldSignalListener`, `WorldSignalEvent`) and `World::DispatchSignal` with re-entrancy depth guard (`MAX_WORLD_SIGNAL_DEPTH = 4`).
- [x] 1.2 Add `WorldSubSystemPhase` (`Input`, `Simulation`, `Pose`, `Effect`, `Presentation`, `END`), `GetTickPhase()`, `GetTickOrder()`, and `PostTick(float)` on `IWorldSubSystem`, and execute subsystems in deterministic sorted order in `World::Tick`.
- [x] 1.3 Add unit tests in `FrameworkTest` covering `WorldSignal` dispatch, cycle depth cap, and `WorldSubSystemPhase` deterministic ordering.

## 2. Animation Core Notifies, Montage Slots & Asset Codecs

- [x] 2.1 Extend `AnimationEvent.h`/`.cpp` with `AnimNotifyTargetKind`, `AnimEventPhase`, `AnimEventEndReason`, spatial & `minWeight` fields on `AnimEventMarker`, duration `AnimNotifyState`, and `AnimNotifyStateTracker` (handling Begin/Tick/End, single-frame skip-overs, loop wraps, interrupts, and forced flush).
- [x] 2.2 Update `AnimationClip`, `AnimationSequencePlayer`, and `AnimationInstanceWorkspace` (including `BlendSpace1D`/`2D`, `StateMachine` crossfades, and Montage `Slot` clips) to collect filtered point markers and reconcile active notify states.
- [x] 2.3 Expose `PlayMontageSlot` / `StopMontageSlot` on `IAnimationInstanceControl` and define `IAnimationAttachmentControl` in `engine/animation/core`.
- [x] 2.4 Upgrade `AnimationAsset` (`.anim` v5 JSON & binary codec, defaulting optional v4 JSON fields) and `SocketAttachmentComponentData` (`slotName`, `followPosition`, `followRotation`, `blendDuration`, `signalBindings`) with full reflection & enum validation in `Animation.Assets.Static`.

## 3. Animation World Dispatch & Runtime Attachment Control

- [x] 3.1 Update `AnimationWorldSystem` (`GetTickPhase() == Pose`) to resolve bone/socket `worldTransform` for point & state notifies, publish deterministically onto `WorldSignalEvent` sorted by Actor UUID, and flush balanced `StateEnd` on stop/reset/rebind/detach.
- [x] 3.2 Implement `PlayMontageSlot` / `StopMontageSlot` (including async clip asset resolution) and `IAnimationAttachmentControl` (`Attach`, `SwitchTarget`, `SwitchSlot`, `Detach` with `keepWorldTransform`, `FindAttachments`) in `AnimationWorldHost` / `AnimationWorldModule`.
- [x] 3.3 Upgrade `SocketAttachmentResolver` & `SocketAttachmentComponent` with smooth world-space socket blending (`blendDuration`), `followPosition`/`followRotation` rules, `AttachmentMissingPolicy::HideAndWarn` (warning + scale hide + auto-restore), and `WorldSignalEvent`-driven `signalBindings`.
- [x] 3.4 Add unit & world integration tests in `AnimationTest` and `Animation.WorldTest` covering notify states, weight filtering, montage events, smooth socket switching, `DetachKeepWorld`, `HideAndWarn`, and signal-driven slot switching.

## 4. Audio Cue Bank & Presentation-Phase Spatial Playback

- [x] 4.1 Extend `AudioPlaybackDesc` (`position`, `velocity`, `bus`), run `AudioSystem` in `WorldSubSystemPhase::Presentation`, apply bus/position/velocity in `AudioSystem::Play`, and reclaim finished non-looping one-shot sources in `AudioSystem::Tick`.
- [x] 4.2 Add `AudioCueEntry` / `AudioCueBankData` (reflected in `Audio.Metadata` with `ASSET_TYPE = "AudioClip"`) and `AudioCueBankComponent` in `Audio.World`.
- [x] 4.3 Subscribe `AudioSystem` to `WorldSignalEvent` to serve `AudioCueBankComponent` (`listenSelf`/`listenParentActor`/`listenActor`, cooldowns, `maxConcurrent`, variance, intensity scaling, 3D one-shot playback, and `StateBegin`/`StateTick`/`StateEnd` voice tracking) with zero dependency on `Animation` or `Particle`.
- [x] 4.4 Add tests in `Audio.WorldTest` verifying Presentation-phase transform sync, one-shot auto-reclamation, and `WorldSignal`-driven spatial one-shot and tracked state playback (including child weapon `listenParentActor`).

## 5. Particle Signal Emission & WorldSignal ParticleCueComponent

- [x] 5.1 Add `ParticleSignalTrigger`, `ParticleSignalAggregation`, and `ParticleEmitterSignalRule` to `ParticleTypes.h` / `ParticleSystemDesc.h` / `ParticleCompiled.h`, reflect in `ParticleReflection.cpp` (`VerifyAllMembersRegistered()`), and validate/compile/hash in `ParticleCompiler.cpp`.
- [x] 5.2 Add `ParticleCueMode`, `ParticleCueEntry` (`ASSET_TYPE = "ParticleEffect"`), `ParticleCueBankData`, and `ParticleCueComponent` in `Particle.Assets` and `Particle.Adaptor`.
- [x] 5.3 Update `ParticleSystem` (`GetTickPhase() == Effect`) to emit rate-limited/aggregated emitter lifecycle, burst, and CPU particle signals onto `WorldSignalEvent` (with guaranteed `StateEnd`), and subscribe to `WorldSignalEvent` to run `ParticleCueComponent` (`BurstAtSignal`, `StateWindowFollow`, `ToggleActorComponent`) using internal cue instances without mutating `World` actor ownership.
- [x] 5.4 Add tests in `ParticleTest` and `Particle.WorldTest` covering signal compilation, rate-limited centroid aggregation, emitter active state lifecycles, and `ParticleCueComponent` reactions (including chained Particle -> Audio via `WorldSignal` with zero cross-dependency).

## 6. Animation Editor Preview & MCP Surface

- [x] 6.1 Extend `CharacterPreviewSettings`, `CharacterPreview`, and `CharacterPreviewView` with optional socket preview attachment (mesh + material + socket + localOffset) and live `WorldSignal` recent event display.
- [x] 6.2 Extend `Animation.Editor.Mcp.Static`: `sky://animation/schema`, `animation_clip` (`notifyStates`, spatial target, `minWeight`), `animation_scene_edit` (`slotName`, `followPosition`, `followRotation`, `blendDuration`, `scaleRule`, `missingPolicy`, `signalBindings`), and `animation_preview` (`play_montage`, `stop_montage`, `recentEvents`), plus MCP tests.

## 7. Build, Boundary & Regression Verification

- [x] 7.1 Configure & build affected targets (`Framework`, `Animation.*`, `Audio.*`, `Particle.*`, `SandboxModule`, and test targets) on Win32 Debug.
- [x] 7.2 Run `CMakeSourceOwnership`, `FrameworkTest`, `AnimationTest`, `Animation.WorldTest`, `Animation.ModuleTest`, `Animation.Editor.McpTest`, `AudioTest`, `Audio.WorldTest`, `ParticleTest`, `Particle.WorldTest`, and cross-subsystem decoupling integration verification.
- [x] 7.3 Verify zero non-ASCII characters in modified C++ files, zero `throw`/`try`/`catch`/`dynamic_cast`, and zero cross-module dependencies between `Animation`, `Audio`, and `Particle`.
