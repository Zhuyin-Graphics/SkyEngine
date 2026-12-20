## Why

SkyEngine's animation subsystem currently supports rigid socket attachments and basic point-in-time `AnimEventMarker` buffers, but lacks duration notify states, spatial bone/socket event resolution, montage slot control/event collection, runtime weapon attachment switching/blending/detaching, deterministic cross-subsystem world tick phases, and a decoupled cross-subsystem event mechanism. Without a domain-neutral world signal pipeline and deterministic subsystem phase ordering, attaching weapons, triggering spatial animation SFX/VFX, or attaching SFX to particle emitters either suffers 1-frame transform lag or forces unwanted cross-subsystem coupling between `Animation`, `Audio`, and `Particle`.

## What Changes

- **Framework World Signal Bus & Deterministic Subsystem Phases (`engine/framework`)**:
  - Add a minimal, domain-neutral `WorldSignal` / `IWorldSignalListener` / `WorldSignalEvent` cross-DLL bus keyed by `World *`, supporting `Instant` and `StateBegin` / `StateTick` / `StateEnd` (with explicit `WorldSignalEndReason`) phases, spatial `worldTransform`, `velocity`, `intensity`, opaque `payloadJson`, and re-entrancy `depth` guard (`<= 4`).
  - Add `WorldSubSystemPhase` (`Input`, `Simulation`, `Pose`, `Effect`, `Presentation`) with `GetTickPhase()`, `GetTickOrder()`, and `PostTick(float)` on `IWorldSubSystem` (backward-compatible defaults) and sort subsystem execution deterministically in `World::Tick` so Pose (`Animation`) -> Effect (`Particle`) -> Presentation (`Audio`) run in same-frame order.
- **Animation Notifies, Montage Slot Control & Runtime Attachment Control (`engine/animation/{core,assets,adaptor,builder}`)**:
  - Extend `AnimationEvent` and `AnimationClip` with spatial bindings (`AnimNotifyTargetKind`: `ActorRoot` / `Socket` / `Bone`, `targetName`, `localOffset`, `followTarget`), `minWeight` filtering, and duration `AnimNotifyState` (`[startTime, endTime]`). Upgrade `.anim` source/product codec (`CURRENT_VERSION = 5`) while cleanly defaulting optional fields on v4 `.anim` JSON sources.
  - Collect clip point markers and active notify states in `AnimationSequencePlayer`, `AnimationInstanceWorkspace` (including `BlendSpace1D`/`2D`, `StateMachine` crossfades, and Montage `Slot` clips), and expose `PlayMontageSlot` / `StopMontageSlot` on `IAnimationInstanceControl`.
  - Dispatch resolved notifies in Phase C of `AnimationWorldSystem` onto `WorldSignalEvent` with deterministic Actor-UUID ordering, resolved bone/socket `worldTransform`, and guaranteed balanced `StateEnd` emission on completion, transition/montage interruption, stop, reset, or actor detach.
  - Extend `SocketAttachmentComponentData` with `slotName`, `followPosition`, `followRotation`, `blendDuration`, and declarative `signalBindings` (switching sockets on matching `WorldSignal` tags with smooth interpolation); implement `AttachmentMissingPolicy::HideAndWarn` (logged warning + zero-scale hide with automatic restore when target returns) and expose `IAnimationAttachmentControl` (`Attach`, `SwitchTarget`, `SwitchSlot`, `Detach` with `keepWorldTransform`, `FindAttachments`).
- **Decoupled Audio Cue Bank & Spatial Voice Management (`engine/audio/{core,assets,adaptor}`)**:
  - Extend `AudioPlaybackDesc` with `position`, `velocity`, and `bus`; upgrade `AudioSystem` (`GetTickPhase() == Presentation`) to route 3D one-shots with bus/position, automatically garbage-collect finished one-shot sources, and track state-driven spatial voices (`StateBegin` / `StateTick` / `StateEnd`).
  - Add reflected `AudioCueBankComponent` (`AudioCueBankData` in `Audio.Metadata` with `ASSET_TYPE = "AudioClip"` for automatic asset packaging dependency discovery) subscribing to `WorldSignalEvent` with zero dependency on `Animation` or `Particle`, supporting own-actor and parent/attached-host signal matching (`listenParentActor`), cooldowns, concurrency limits, volume/pitch randomization, intensity scaling, and continuous socket/particle position tracking.
- **Decoupled Particle Signal Emission & Cue Response (`engine/particle/{core,assets,adaptor,builder}`)**:
  - Add `ParticleEmitterSignalRule` to `ParticleEmitterDesc` (reflected and compiled into `CompiledEmitterProgram`) supporting emitter lifecycle (`ON_EMITTER_START`, `ON_EMITTER_LOOP`, `ON_EMITTER_COMPLETE`, `EMITTER_ACTIVE_STATE`, `ON_BURST` on both CPU and GPU emitters) and rate-limited/aggregated per-particle triggers (`ON_PARTICLE_BIRTH`, `ON_PARTICLE_DEATH`, `ON_PARTICLE_COLLIDE` with `First` / `Centroid` / `MaxSpeed` aggregation on CPU emitters), dispatching onto `WorldSignalEvent` with zero dependency on `Audio` or `Animation`.
  - Add reflected `ParticleCueComponent` (`ParticleCueBankData` in `Particle.Assets` with `ASSET_TYPE = "ParticleEffect"`) subscribing to `WorldSignalEvent` in `ParticleSystem` (`GetTickPhase() == Effect`) to trigger bursts or state-windowed particle effects at resolved world transforms (including parent/host signal matching).
- **Animation Editor Preview & MCP Surface (`engine/animation/editor`)**:
  - Extend `CharacterPreviewSettings` / `CharacterPreview` with optional socket preview attachment (mesh + target socket + local offset) and live recent notify/signal inspection.
  - Extend `Animation.Editor.Mcp.Static`: `animation_clip` supports `notifyStates`, spatial bindings, and `minWeight`; `animation_preview` supports `play_montage` / `stop_montage` and returns `recentEvents`; `animation_scene_edit` supports `slotName`, `followPosition`, `followRotation`, `blendDuration`, and `signalBindings`.

## Capabilities

### New Capabilities
<!-- None; this change extends existing canonical domain specs cleanly. -->

### Modified Capabilities
- `world`: Add domain-neutral `WorldSignal` cross-DLL event bus with re-entrancy depth guard and deterministic `WorldSubSystemPhase` / `PostTick` execution ordering.
- `animation`: Add duration `AnimNotifyState`, spatial notify bindings, weight filtering, Montage `Slot` control/event collection, Phase C `WorldSignal` dispatch with guaranteed `StateEnd`, and runtime `IAnimationAttachmentControl` (smooth socket switching, `DetachKeepWorld`, declarative `signalBindings`, and `HideAndWarn`).
- `animation-mcp`: Extend `animation_clip`, `animation_preview`, `animation_scene_edit`, and `sky://animation/schema` for notify states, montage slots, recent events, and enhanced socket attachments.
- `audio`: Add `AudioSystem` `Presentation` phase ordering, spatial/bus one-shot playback with auto-GC, tracked state voices, and reflected `AudioCueBankComponent` subscribing to `WorldSignalEvent`.
- `particle`: Add `ParticleSystem` `Effect` phase ordering, `ParticleEmitterSignalRule` emission with rate-limiting/aggregation to `WorldSignalEvent`, and reflected `ParticleCueComponent` subscribing to `WorldSignalEvent`.

## Impact

- `engine/framework/{include,src,test}` (`WorldSignal`, `IWorldSubSystem` phases & deterministic `World::Tick`)
- `engine/animation/{core,assets,adaptor,builder,editor}` (notifies, montages, attachment control, preview, MCP)
- `engine/audio/{core,assets,adaptor}` (`AudioPlaybackDesc`, `AudioSystem`, `AudioCueBankComponent`)
- `engine/particle/{core,assets,adaptor,builder}` (`ParticleEmitterSignalRule`, `ParticleCueComponent`, `ParticleSystem`)
- Zero new cross-subsystem compile/link dependencies between `Animation`, `Audio`, and `Particle`.
