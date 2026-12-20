# Design: Decoupled Animation Notifies, Runtime Attachments & Cross-Subsystem World Signals

## Context

SkyEngine enforces strict bottom-up subsystem isolation (`AGENTS.md`): `Animation`, `Audio`, and `Particle` are independent engine subsystems that must not depend on each other at compile or link time, while optional build switches (`SKY_BUILD_ANIMATION`, `SKY_BUILD_AUDIO`, `SKY_BUILD_PARTICLE`) allow any subset to be disabled.

Today:
- `World::subSystems` is an `std::unordered_map` ticked in arbitrary hash order, causing 1-frame transform lag when an `AudioSourceComponent` or `ParticleComponent` actor is attached to an animated socket.
- `AnimationWorldSystem` stores fired `AnimEventMarker`s in `ActorInstance::lastEvents` without dispatching them, lacks duration notify states (`Begin`/`Tick`/`End`), lacks spatial bone/socket bindings and weight filtering, and does not expose or collect events from Montage `Slot` clips.
- `SocketAttachmentComponent` supports static socket/bone attachment and topological chains, but lacks runtime slot switching with smooth blending, detach-preserving-world-transform, declarative signal-driven rebinding, and `AttachmentMissingPolicy::HideAndWarn`.
- `AudioSystem::Play` ignores 3D position and bus assignment, never reclaims finished one-shot sources, and has no event-driven cue bank.
- `ParticleSystem` emits internal `GpuParticleEvent`s for sub-emitters, but has no external signal rules or signal-driven cue spawning.

## Goals / Non-Goals

**Goals:**
- Provide a minimal, domain-neutral `WorldSignal` bus and deterministic `WorldSubSystemPhase` pipeline in `engine/framework` so `Animation`, `Particle`, `Audio`, and future `Physics`/`Script`/Gameplay systems interoperate with zero pairwise compile/link coupling.
- Complete animation point & duration notify states (`Begin`/`Tick`/`End` with guaranteed `End` on interrupt/stop/reset/detach), Montage `Slot` control/event collection, and runtime/signal-driven weapon attachment switching, blending, and detaching.
- Provide first-class, data-driven `AudioCueBankComponent` and `ParticleCueComponent` + `ParticleEmitterSignalRule` with rate limiting, aggregation, cooldowns, concurrency caps, and automatic asset dependency tracking (`ASSET_TYPE`).
- Expose full authoring, preview, and inspection parity in `CharacterPreview` and `Animation.Editor.Mcp.Static`.

**Non-Goals:**
- No pairwise bridge modules (e.g., `AnimationAudioBridge`, `ParticleAudioBridge`) and no cross-links between `Animation`, `Audio`, and `Particle`.
- No GPU-to-CPU synchronous readback for per-particle GPU events (`ON_PARTICLE_BIRTH`/`DEATH`/`COLLIDE` emit from CPU-simulated emitters; emitter lifecycle & burst signals work identically for both CPU and GPU emitters).
- No weapon gameplay logic (damage, inventory, hitboxes) inside `engine/animation`; attachment slots and signal bindings remain purely generic socket/slot primitives.

## Decisions

### 1. Minimal `WorldSignal` Bus on `Framework::World` vs. Subsystem-Owned Buses
- **Decision**: Define `WorldSignal`, `IWorldSignalListener`, `WorldSignalEvent = Event<IWorldSignalListener>` (keyed by `World *`), and `World::DispatchSignal(WorldSignal)` in `engine/framework`.
- **Rationale**: Using `Event<T>` (backed by `Singleton<Storage>` in `Environment`) works seamlessly across module DLL boundaries with zero cross-subsystem dependencies. Storing `signalDispatchDepth` on `World` enforces a cross-DLL-safe re-entrancy cap (`MAX_WORLD_SIGNAL_DEPTH = 4`) so chained reactions (`Animation -> Particle -> Audio`) work while misconfigured cycles terminate safely.
- **Alternatives rejected**:
  - *Animation-only `IAnimationEventBus`*: would force `Audio.World` and `Particle.World` to link `Animation` headers or require N*M bridge modules.
  - *Global `engine/interface`*: forbidden by `AGENTS.md` due to wide coupling; `WorldSignal` contains only `Core` math/name/UUID primitives and zero domain types.

### 2. Deterministic `WorldSubSystemPhase` Execution Order
- **Decision**: Add `WorldSubSystemPhase` (`Input`, `Simulation`, `Pose`, `Effect`, `Presentation`, `END`) plus `GetTickPhase()`, `GetTickOrder()`, and `PostTick(float)` virtuals with backward-compatible defaults on `IWorldSubSystem`, and maintain a deterministically sorted vector `(phase, order, name)` inside `World`.
- **Rationale**: Ensures same-frame propagation `Simulation -> Animation (Pose) -> Particle (Effect) -> Audio (Presentation)` so socket-attached particles and audio sources observe updated transforms on the same frame with zero lag and deterministic cross-platform ordering.

### 3. Semantic Tag Separation for Asset Reusability & Packaging
- **Decision**: `.anim` clips and `.particle` emitters author only symbolic `Name` signal tags (plus optional spatial binding & rate limits), never `AudioClip` or `ParticleEffect` UUIDs. Concrete asset UUIDs live in reflected `AudioCueBankComponent` / `ParticleCueComponent` entries tagged with `CommonPropertyKey::ASSET_TYPE`.
- **Rationale**: One `walk.anim` or `explosion.particle` can be reused across characters/weapons/environments with different audio/VFX banks, `CollectPersistentAssetReferences` automatically discovers all referenced `AudioClip` and `ParticleEffect` assets for cooking/packaging, and weapon actors can use `listenParentActor`/`listenActor` to react to host swing signals with weapon-specific SFX/VFX.

### 4. Dual-Layer Storm Protection for Particle Signals
- **Decision**: Enforce rate-limiting (`minIntervalSeconds`, `maxSignalsPerFrame`) and spatial aggregation (`FIRST`, `CENTROID`, `MAX_SPEED`) on `ParticleEmitterSignalRule`, plus per-cue `cooldownSeconds` and `maxConcurrent` on `AudioCueBankComponent` and `ParticleCueComponent`.
- **Rationale**: Prevents hundreds of simultaneous particle births/deaths/collisions from exhausting audio voices or spawning unbounded sub-effects.

### 5. Safe Transient Cue Spawning Inside `ParticleSystem`
- **Decision**: `ParticleCueComponent` burst/state-window effects run as internal cue-owned `ParticleSystem::Instance` entries rather than creating/destroying `World` actors during `OnWorldSignal`.
- **Rationale**: Signal dispatch may occur inside `World::Tick` or while actor membership is locked; keeping cue instances internal to `ParticleSystem` avoids membership re-entrancy and cleans up automatically on `StateEnd`, `StopSimulation`, `OnWorldReset`, or `OnDetachFromWorld`.

### 6. `AnimNotifyStateTracker` and Balanced Lifecycle Guarantees
- **Decision**: Track active `AnimNotifyState` instances by `(sourceId, stateIndex)` with stable `Uuid stateInstanceId` across `StateBegin -> StateTick* -> StateEnd`, handling single-frame skip-overs (emitting `StateBegin` + `StateEnd(Completed)`), transition/montage interrupts (`Interrupted`), and forced flush (`Reset` / `Detached`) on stop/reset/rebind/detach.
- **Rationale**: Guarantees tracked audio loops and state-window particles never leak orphaned voices or infinite emitters when animations are interrupted or actors are destroyed.

## Risks / Trade-offs

- **`.anim` Binary Product Version Bump (`v4 -> v5`)** -> Any cooked v4 `.anim` binary requires recooking (consistent with SkyEngine's fail-fast `UnsupportedVersion` policy). `.anim` JSON sources remain forward-compatible by treating new event fields (`targetKind`, `targetName`, `localOffset`, `minWeight`) and `notifyStates` as optional with sensible defaults.
- **Transient Particle Cue Instances vs. Actor Hierarchy** -> Transient cue instances managed inside `ParticleSystem` are positioned via `WorldSignal::worldTransform` (updated every frame for `StateTick`), avoiding `World` actor mutation during tick; persistent attached particles continue to use normal `Actor` + `ParticleComponent` + `SocketAttachmentComponent`.
- **`AttachmentMissingPolicy::HideAndWarn` Visual Hiding** -> Without introducing Aurora dependencies into `Animation.World`, `HideAndWarn` logs a once-per-transition warning and collapses the attached actor's local scale to zero via `PreparedTransformUpdates`, restoring its computed scale automatically once the target socket resolves again.
