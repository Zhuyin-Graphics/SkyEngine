## ADDED Requirements

### Requirement: Spatial Animation Point Notifies, Duration Notify States & Montage Slot Dispatch

`AnimationClip` and `.anim` v5 source/product codecs SHALL support spatial point notifies (`AnimEventMarker` with optional `AnimNotifyTargetKind` `ActorRoot`/`Socket`/`Bone`, `targetName`, `localOffset`, and `minWeight`) and duration notify states (`AnimNotifyState` with `[startTime, endTime]`, spatial target, `followTarget`, and `minWeight`). `AnimationSequencePlayer` and `AnimationInstanceWorkspace` (including `BlendSpace1D`/`2D`, `StateMachine` blends, and Montage `Slot` playback exposed via `IAnimationInstanceControl::PlayMontageSlot` / `StopMontageSlot`) SHALL collect filtered point markers and reconcile active notify state lifecycles (`StateBegin` / `StateTick` / `StateEnd`, including single-frame skip-overs and interruption cleanup). During Phase C, `AnimationWorldSystem` (`GetTickPhase() == Pose`) SHALL resolve bone/socket `worldTransform`s, publish fired notifies deterministically onto `WorldSignalEvent` sorted by Actor UUID, and guarantee balanced `StateEnd` emission on completion, transition/montage interruption, stop, world reset, rebind, or actor detach while keeping zero dependency on `Audio` or `Particle`.

#### Scenario: Active notify state tracks socket world transform and emits balanced StateEnd on interruption

- **WHEN** a character plays an animation or montage slot containing a spatial `AnimNotifyState` bound to a weapon socket with `followTarget = true`, ticks across its active window, and is interrupted by a state transition, `StopMontageSlot`, or actor detach
- **THEN** Phase C dispatches `StateBegin`, per-tick `StateTick` with updated socket `worldTransform` and `normalizedTime`, and exactly one matching `StateEnd` with the same `stateInstanceId` and appropriate `endReason` (`Interrupted` or `Detached`)

#### Scenario: Blended-out clips respect minWeight threshold

- **WHEN** a blend node evaluates a clip whose effective weight is below a marker's or notify state's `minWeight`
- **THEN** that marker or notify state SHALL NOT fire while below threshold and SHALL cleanly end if it was previously active

### Requirement: Runtime Attachment Control, Smooth Socket Transitions & Signal-Driven Rebinding

`SocketAttachmentComponentData` SHALL support `slotName`, `followPosition`, `followRotation`, `blendDuration`, and declarative `signalBindings`, and `Animation.World` SHALL implement `IAnimationAttachmentControl` (`Attach`, `SwitchTarget`, `SwitchSlot`, `Detach` with `keepWorldTransform`, and `FindAttachments`). Switching a socket with `blendDuration > 0` SHALL smoothly interpolate in world space across ticks without popping, `Detach(..., keepWorldTransform = true)` SHALL preserve the actor's world transform, `AttachmentMissingPolicy::HideAndWarn` SHALL log a warning and collapse local scale to zero while the target is missing (restoring once resolved), and matching `WorldSignal` tags on the target actor SHALL automatically execute configured `signalBindings`.

#### Scenario: Animation signal switches weapon from back socket to hand socket with smooth blend and detach preserves world pose

- **WHEN** a weapon actor with `SocketAttachmentComponent` (`slotName = "MainWeapon"`, initially bound to `"socket_back"`) declares a `signalBinding` for `"weapon.equip_hand"` targeting `"socket_hand_r"` with `blendDuration = 0.1f`, the host animation emits `"weapon.equip_hand"`, and later `IAnimationAttachmentControl::Detach(..., true)` is called
- **THEN** the weapon smoothly blends from the back socket transform to the hand socket transform over `0.1s` without popping, and detaching with `keepWorldTransform = true` leaves the weapon at its current world transform
