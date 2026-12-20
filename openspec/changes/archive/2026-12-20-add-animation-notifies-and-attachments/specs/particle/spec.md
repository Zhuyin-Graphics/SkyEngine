## ADDED Requirements

### Requirement: Effect-phase Particle signal rules and WorldSignal ParticleCueComponent

`ParticleSystem` SHALL run in `WorldSubSystemPhase::Effect` (after `Pose` and before `Presentation`) so socket-attached particle emitters read same-frame transforms and particle-emitted signals are observed by `Audio` on the same frame. `ParticleEmitterDesc` and `CompiledEmitterProgram` SHALL support reflected `ParticleEmitterSignalRule` entries covering emitter lifecycle/burst triggers (`ON_EMITTER_START`, `ON_EMITTER_LOOP`, `ON_EMITTER_COMPLETE`, `EMITTER_ACTIVE_STATE`, `ON_BURST` on both CPU and GPU emitters) and rate-limited, spatially aggregated CPU particle events (`ON_PARTICLE_BIRTH`, `ON_PARTICLE_DEATH`, `ON_PARTICLE_COLLIDE` with `FIRST`/`CENTROID`/`MAX_SPEED` aggregation, `minIntervalSeconds`, and `maxSignalsPerFrame`), publishing onto `WorldSignalEvent` with guaranteed `StateEnd` on completion/reset/detach and zero dependency on `Audio` or `Animation`. `Particle.Assets` and `Particle.World` SHALL provide reflected `ParticleCueComponent` (`ParticleCueBankData` with `ParticleCueEntry::effect` annotated with `ASSET_TYPE = "ParticleEffect"`) subscribing to `WorldSignalEvent` (supporting `listenSelf`, `listenParentActor`, `listenActor`, cooldowns, concurrency caps, `BurstAtSignal`, `StateWindowFollow`, and `ToggleActorComponent`) without mutating `World` actor membership during signal dispatch.

#### Scenario: Particle emitter emits aggregated lifecycle and death signals consumed by decoupled listeners

- **WHEN** a particle emitter with `EMITTER_ACTIVE_STATE` and `ON_PARTICLE_DEATH` (`CENTROID` aggregation, `maxSignalsPerFrame = 1`) simulates a burst whose particles die in the same frame and then completes
- **THEN** `ParticleSystem` emits `StateBegin`/`StateTick`/`StateEnd` for the active emitter window and at most one aggregated `Instant` signal at the dying particles' centroid with normalized `intensity`

#### Scenario: ParticleCueComponent triggers burst and state-following VFX from external WorldSignal

- **WHEN** an actor carries `ParticleCueComponent` mapping `"vfx.sword_trail"` (`StateWindowFollow`) and `"vfx.hit_spark"` (`BurstAtSignal`) to `ParticleEffect` assets and matching `WorldSignal`s arrive
- **THEN** `ParticleSystem` spawns internal cue-owned particle instances positioned at `signal.worldTransform * localOffset`, updates them on `StateTick`, drains/cleans them on `StateEnd` or burst expiry, and never mutates `World` actor ownership during dispatch
