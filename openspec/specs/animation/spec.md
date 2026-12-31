# animation Specification

## Purpose

Define SkyEngine's unified animation subsystem architecture: Core-only runtime (`Skeleton` with sockets and `HumanoidRigMap`, `AnimPose`, `AnimationClip` with SoA TRS/curves/events/ACL2, `IkSolvers`, Graph v3 immutable `CompiledAnimationProgram` + allocation-free `AnimationInstanceWorkspace`), offline authoring split (`Animation.Authoring.Static`), `.skeleton`/`.anim`/`.graph`/`.skinrig` asset and cook pipelines, three-phase parallel `AnimationWorldSystem` evaluation with multi-stage pose contributors, rigid socket attachments, and multi-part follower skeletal pose sharing.
## Requirements
### Requirement: Unified Core Runtime, Offline Authoring Split & Graph v3 Execution

`engine/animation/core` SHALL expose a single runtime target `Animation` (linking only `Core` and optional ACL2 decompression) defining `Skeleton` (1..256 validated parent-first bones, named `SocketData` tracked by `socketRevision` independent of `boneTopologySignature`, and optional `HumanoidRigMap`), `AnimPose`, `AnimationClip` (SoA TRS `Step`/`Linear`/`CubicSpline` tracks, scalar float curves, `AnimEventMarker`s, `ExtractRootDelta`, and optional hierarchical ACL2 payloads with reusable decompression scratch), `IkSolvers` (`TwoBoneIK`, `LookAt`, `FABRIK`, `ApplyFootPlantLock`), and Graph v3 (`GraphDefinition` -> immutable shareable `CompiledAnimationProgram` + allocation-free `AnimationInstanceWorkspace` + per-worker `AnimationWorkerScratch`), and SHALL isolate offline rigging/compression (`AnimationClipCompressor`, `AutoSkinning`, `ClipAuthoring`) in sibling `Animation.Authoring.Static`. All contiguous enums SHALL define an exclusive `END` sentinel, and every executable graph SHALL have exactly one root `Output` node with all `GraphState`s owned by composable `StateMachine` nodes.

#### Scenario: Shared compiled graph evaluates BlendSpace, layered/additive blends, cached poses, Slot, IK, and StateMachine transitions without heap allocation

- **WHEN** a Graph v3 asset combining `StateMachine` (with `AnyState`, `Trigger`, `Crossfade`/`Inertialization` transitions, and `SyncGroup`s), `BlendSpace1D`/`2D`, `LayeredBoneBlend`, `AdditiveBlend`, `SaveCachedPose`/`UseCachedPose`, `Slot`, and IK nodes compiles into a `CompiledAnimationProgram` and ticks multiple `AnimationInstanceWorkspace`s with a `AnimationWorkerScratch`
- **THEN** compilation produces deterministic canonical indices and dependencies (preserving prior output on validation error), independent workspaces advance without mutating the shared program or allocating heap memory during evaluation, and adding or editing skeleton sockets bumps `socketRevision` without changing `boneTopologySignature`

### Requirement: Unified `.skeleton`/`.anim`/`.graph`/`.skinrig` Asset & Cook Pipeline

`Animation.Assets.Static` (with sole metadata owner `Animation.GraphAssets`) and `Animation.Builder.Static` SHALL standardize on human/AI-readable `.skeleton` (v2, with non-mutating local-candidate binary `SkeletonAssetData::Load` using `LoadCheckedCount`/`LoadStringBounded` and `archive.Invalidate()` on failure), `.anim` (v5 JSON source -> v5 ACL2/raw cooked binary product implementing `ValidateBulk(uint64_t)`, checked 32-bit bulk bounds, strictly positive finite `frameRate > 0` across `AnimationClip::Validate`, `ParseAnimJsonSource`, `PopulateFromClip`, `BuildBulk`, and `Load`, and non-mutating local-candidate `AnimationClipAssetData::Load` returning `AnimationStatus` with default unloaded `validation` state so failed loads never modify `*this`, strictly rejecting legacy v4), `.graph` (v3, with non-mutating local-candidate binary `GraphAssetData::Load` checking remaining stream bytes before string/vector allocation and calling `archive.Invalidate()` on failure), and `.skinrig` JSON recipes with strict enum/UUID/schema validation and per-asset immutable clip/graph caching; `Aurora.Cook` SHALL support `.skymesh` optional `rig`/`skinning` recipes, `AuroraSkinRigBuilder` (`.skinrig` -> atomic `AuroraMesh` + `AuroraSkin` + optional `AuroraSkeleton`), and `AuroraMeshBuilder` `aiScene::mAnimations` clip extraction.

#### Scenario: `.anim` JSON cooks through hierarchical ACL2 and `.skinrig` builds normalized <=4-weight skinned meshes

- **WHEN** `ClipBuilder` builds an `.anim` source (rejecting legacy `.clip` extensions) with ACL2 enabled, or `AuroraSkinRigBuilder` builds a `.skinrig` recipe (`RigidPart`/`BoneCapsule`/`GeodesicVoxel` with overrides, mirroring, and smoothing)
- **THEN** `ClipBuilder` emits a v5 cooked binary with hierarchical ACL2 payload that decompresses via reusable scratch within tolerance, and `AuroraSkinRigBuilder` produces normalized `<= 4`-weight skinning data bound to the target skeleton

### Requirement: Deterministic Parallel World Evaluation & Multi-Stage Pose Contributors

`Animation.World.Static` (`AnimationWorldSystem` + thin 4-interface `AnimationWorldHost`) SHALL execute active animation instances in three phases: Phase A main-thread snapshot and `CounterPtr` lease pinning, Phase B adaptive chunked `Core::ThreadPool` worker evaluation using `ThreadContext`-owned `AnimationWorkerScratch` (governed by `AnimationWorldConfig` with serial fallback below threshold and inline execution of leading `WorkerThreadSafe` contributors), and Phase C deterministic Actor-UUID-sorted main-thread commit running remaining `IAnimationPoseContributor` stages (`PreIK`, `IK`, `PostIK`, `PhysicsSecondary`, `FinalOverride`), freezing `poseRevision`, and dispatching `AnimationEvent`s.

#### Scenario: Parallel crowd evaluation matches serial determinism and suppresses idle revision churn

- **WHEN** an animation world evaluates active instances exceeding `AnimationWorldConfig::serialThreshold` with `parallelEval` enabled and pauses idle instances
- **THEN** worker threads evaluate workspaces concurrently without locks or `World`/`AssetManager` calls, `Describe`/`Query` read frozen snapshots without re-running contributors, paused unchanged instances do not increment `poseRevision`, and teardown/hot-reload drains in-flight work before mutating or freeing workspaces

### Requirement: Rigid Socket Attachments & Multi-Part Follower Pose Sharing

`SocketAttachmentComponent` SHALL bind child or referenced Actors to a target Actor's `Socket` or `Bone` with `localOffset` and `SocketScaleRule`, resolved in acyclic topological order (covering socket targets and transform ancestors) during Phase C and committed via `PreparedTransformUpdates` without dirtying authored scene layers. `IAnimationPoseQuery` SHALL expose evaluated bone/socket transforms to non-renderer consumers, `SkeletalMeshComponent` SHALL support `SkeletalPoseMode::FollowActorPose` with `poseTargetActor` to share a leader Actor's evaluated pose across multi-part follower meshes, and Aurora runtime/adaptor targets (`Aurora.Core`, `Aurora.Assets`, `Aurora.Adaptor`, `Aurora.Metadata`, `Aurora.Render`) SHALL remain zero-dependency on `Animation` by consuming `ISkeletalRigSource` and `ISkeletalPoseSource` defined in `Aurora.Renderer.Interface` and implemented by `Animation.World`.

#### Scenario: Chained socket attachments and follower armor meshes update on the same frame

- **WHEN** an Actor attaches to a character's hand socket (with a secondary attachment chained to it) and a follower `SkeletalMeshComponent` uses `SkeletalPoseMode::FollowActorPose` targeting the same character
- **THEN** Phase C resolves attachment transforms topologically in the same frame via `PreparedTransformUpdates` (falling back to reference pose in edit mode without dirtying authored scene layers), and `RenderSceneBridge` drives the follower mesh from the leader's pose snapshot

### Requirement: Spatial Animation Point Notifies, Duration Notify States & Montage Slot Dispatch

`AnimationClip` and `.anim` v5 source/product codecs SHALL support spatial point notifies (`AnimEventMarker` with optional `AnimNotifyTargetKind` `ActorRoot`/`Socket`/`Bone`, `targetName`, `localOffset`, and `minWeight`) and duration notify states (`AnimNotifyState` with `[startTime, endTime]`, spatial target, `followTarget`, and `minWeight`). `AnimationSequencePlayer` and `AnimationInstanceWorkspace` (including `BlendSpace1D`/`2D`, `StateMachine` blends, and Montage `Slot` playback exposed via `IAnimationInstanceControl::PlayMontageSlot` / `StopMontageSlot`) SHALL collect filtered point markers and reconcile active notify state lifecycles (`StateBegin` / `StateTick` / `StateEnd`, including single-frame skip-overs and interruption cleanup). During Phase C, `AnimationWorldSystem` (scheduled in group `"Pose"`, running after `"Simulation"`) SHALL resolve bone/socket `worldTransform`s, publish fired notifies deterministically onto `WorldSignalEvent` sorted by Actor UUID using `Name`-keyed signal attributes (`"phase"`, `"stateId"`, `"endReason"`, `"transform"`, `"intensity"`, `"normalizedTime"`, `"payload"`), and guarantee balanced `StateEnd` emission on completion, transition/montage interruption, stop, world reset, rebind, or actor detach while keeping zero dependency on `Audio` or `Particle`.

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

