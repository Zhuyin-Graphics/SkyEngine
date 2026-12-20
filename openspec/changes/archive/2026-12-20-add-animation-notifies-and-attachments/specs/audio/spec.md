## ADDED Requirements

### Requirement: Presentation-phase spatial playback, one-shot reclamation & WorldSignal AudioCueBank

`AudioSystem` SHALL run in `WorldSubSystemPhase::Presentation` so socket-attached `AudioSourceComponent` transforms synchronize on the same frame as `Animation` and `Particle`. `AudioPlaybackDesc` SHALL carry `position`, `velocity`, and `bus`, and `AudioSystem::Play` SHALL apply bus routing and 3D spatial coordinates while reclaiming finished non-looping sources automatically during `Tick`. `Audio.Metadata` and `Audio.World` SHALL provide reflected `AudioCueBankComponent` (`AudioCueBankData` with `AudioCueEntry::clip` annotated with `ASSET_TYPE = "AudioClip"`) subscribing to `WorldSignalEvent` with zero compile/link dependency on `Animation` or `Particle`, supporting own-actor and parent/explicit-actor matching (`listenSelf`, `listenParentActor`, `listenActor`), cooldowns, concurrency limits, volume/pitch variance, intensity scaling, 3D one-shot triggers on `Instant`, and position/velocity-tracked voices across `StateBegin`/`StateTick`/`StateEnd`.

#### Scenario: Animation or particle WorldSignal plays spatial audio cue and tracks state movement without cross-module dependency

- **WHEN** an actor (or child weapon actor with `listenParentActor = true`) carries `AudioCueBankComponent` mapping `"sfx.swing"` and `"sfx.fire_loop"` to `AudioClip` assets and matching `Instant` or `StateBegin`/`StateTick`/`StateEnd` `WorldSignal`s are dispatched
- **THEN** `AudioSystem` plays spatialized audio at `signal.worldTransform.translation` on the configured bus honoring cooldowns and `maxConcurrent`, updates tracked voice position/intensity on `StateTick`, stops tracked voices on `StateEnd` (when `stopOnStateEnd` is true), and reclaims finished one-shot sources on subsequent ticks
