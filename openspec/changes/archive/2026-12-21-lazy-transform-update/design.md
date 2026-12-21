## Context

`TransformComponent` (`engine/framework/src/world/TransformComponent.cpp`) previously executed eager full-subtree recomputation and recursive `ITransformEvent` broadcast on every `SetLocal*`/`SetWorld*` call, and recomputed `data.global.ToMatrix()` on every `GetWorldMatrix()` read.

Meanwhile, downstream engine systems (`RenderSceneBridge`, `AnimationWorldSystem`, `SocketAttachmentResolver`, `ParticleSystem`, `WeatherVolumeComponent`, `PhysicsBodyComponent`) read `GetWorldMatrix()` / `GetWorldTransform()`, and future multi-threaded read phases (parallel culling, render scene extraction, simulation read jobs) require `const` transform getters to perform zero internal mutations.

Additionally, `Transform::operator*` (`engine/core/include/core/math/Transform.h`) composes `scale = scale * rhs.scale`, which cannot represent shear or rotated non-uniform parent scale when a rotated child inherits non-uniform scale from an ancestor.

## Goals / Non-Goals

**Goals:**

- Coalesce repeated local/world transform writes and descendant propagation into a single top-down resolve pass and single `ITransformEvent` delivery per affected actor via `ScopedTransformBatch` / `World::FlushDirtyTransforms()`.
- Guarantee lock-free, race-free concurrent multi-threaded reads on `const GetWorldTransform()` and `const GetWorldMatrix()` (zero `mutable` fields, zero mutation in `const` getters).
- Preserve backward-compatible immediate visibility for ad-hoc writes outside an active transform batch.
- Cache exact affine `Matrix4 worldMatrix` (`parent->worldMatrix * local.ToMatrix()`) in `TransformComponent` and `PreparedTransformUpdates`, preserving shear under non-uniform parent scale, while flagging shear transitions with a one-time diagnostic warning.
- Maintain zero dangling entries in `World`'s dirty queue across detach, destroy, and `World::Reset()`.

**Non-Goals:**

- Read-time `mutable` lazy evaluation inside `const` getters (explicitly rejected due to concurrent read data races).
- Changing the serialized `TransformData` schema (`local` + `parent`) or replacing `Transform` with a 4x4 matrix.
- Introducing a separate SoA scene-graph service (can be layered later behind the same batch/flush boundary if profiling demands it).

## Decisions

### D1: Multithread-safe batched/deferred flush instead of read-time `mutable` lazy evaluation

`TransformComponent` keeps `GetWorldTransform()` and `GetWorldMatrix()` strictly `const` with zero `mutable` state and zero writes.

- **Outside a batch** (`!world || !world->IsTransformBatchActive()`): writes eagerly compute `data.global` and `worldMatrix` top-down across the affected subtree and then broadcast `ITransformEvent` (with a zero-allocation leaf fast path). Callers performing ad-hoc writes outside batches see immediate consistency.
- **Inside a batch** (`ScopedTransformBatch` / `World::BeginTransformBatch()` .. `EndTransformBatch()`, supporting nesting via `transformBatchDepth`): `SetLocal*` / `SetParentPreserveLocal` / `OnSerialized` mark the subtree dirty (`worldDirty = true`, `notifyPending` preserved/set) with O(1) short-circuiting on already-dirty subtrees and enqueue the root in `World::dirtyTransforms` (O(1) swap-remove tracked via `dirtyQueueIdx`). Mid-batch `SetWorld*` and world-preserving `SetParent` resolve only their required dirty ancestor chain (`ResolveChainForWrite()`) while preserving pending notifications and enqueueing any still-dirty children to keep the dirty-queue root invariant intact.
- **Flush points**: `World::FlushDirtyTransforms()` runs automatically when the outermost `ScopedTransformBatch` exits, at `World::Tick` phase boundaries (O(1) early return when empty), or when invoked explicitly. Flush resolves all dirty subtrees strictly top-down (walking up to the highest dirty ancestor) before dispatching coalesced `ITransformEvent` notifications with actor/component incarnation checks.

**Alternative rejected**: `mutable bool dirty` + `EnsureGlobalUpdated()` inside `const GetWorldTransform()`. Concurrent worker threads reading sibling transforms sharing a dirty ancestor would race on the ancestor's `dirty` flag and cached transform, causing undefined behavior without locks or atomic state machines on every read.

### D2: Cached exact affine `Matrix4` + non-uniform scale shear detection & policy

`Transform::operator*` remains pure TRS composition (documented in `Transform.h`) for physics/gameplay/serialization compatibility, supplemented by:

- `Transform::HasNonUniformScale(eps)` and `Transform::WouldShear(parent, child, eps)` using the exact commutation test `|(s_i - s_j) * R_{ij}| > tol` on the normalized child rotation matrix (invariant to `-q == q` and unnormalized quaternions, and zero false positives for rotations solely around the unique scale axis).
- `TransformComponent` caches `Matrix4 worldMatrix` (initialized to thread-safe `static const Matrix4::Identity()`) and computes `worldMatrix = parent->worldMatrix * data.local.ToMatrix()`, returning `const Matrix4 &GetWorldMatrix() const noexcept` (zero per-read matrix build and zero 64-byte return copies).
- `TransformComponent::HasShearedWorldMatrix()` tracks whether `worldMatrix` contains inherited or local shear (`parent->worldMatrixSheared || Transform::WouldShear(parent->data.global, data.local)`). Entering the sheared state logs a one-time `LOG_W` per actor transition so sheared hierarchies are never silent and never spam logs every frame.

### D3: Lifecycle safety and `PreparedTransformUpdates` integration

- `TransformComponent::OnDetachFromWorld()` and `~TransformComponent()` unregister from `World::dirtyTransforms` in O(1), enqueue any remaining dirty children still attached to that `World`, and resolve detached dirty actors so detached instances retain consistent world transforms (skipping wasted math when `World::tearingDown` is set during `Reset()`/`~World()`).
- `PreparedTransformUpdates::Prepare()` and `Check()` reject targets/ancestors with unflushed `worldDirty == true` (avoiding side effects on failed prepare), compute exact `afterWorldMatrix` and `afterSheared` in topological order, and apply them atomically in `Commit()`.

## Risks / Trade-offs

- [Callers reading `GetWorldTransform()` / `GetWorldMatrix()` inside an open `ScopedTransformBatch` before flushing] → Documented contract: callers that need intermediate world reads mid-batch either call `World::FlushDirtyTransforms()` or avoid opening a batch around interleaved read-after-write loops. `SetWorld*` and `SetParent` handle mid-batch resolution internally.
- [Additional memory per `TransformComponent`] → Adds one cached `Matrix4` (64 bytes) plus queue bookkeeping (`dirtyWorld`, `dirtyQueueIdx`, `recomputeCount`, flags ~32 bytes), traded for O(1) zero-compute `GetWorldMatrix()`, exact affine shear preservation, and O(1) dirty-queue detach.
- [Existing `Matrix4::Identity()` thread safety] → Converted function-local `static Matrix4` with per-call field writes to `static const Matrix4` so concurrent threads calling `Matrix4::Identity()` never data-race.

## Migration Plan

1. Add `HasNonUniformScale`, `WouldShear`, and scale-policy docs to `Transform.h`; make `Matrix4::Identity()` `static const` in `Matrix4.inl`.
2. Add `ScopedTransformBatch`, `BeginTransformBatch`/`EndTransformBatch`, `FlushDirtyTransforms`, O(1) dirty-queue tracking, teardown safety, and `World::Tick` phase-boundary sync points to `World`.
3. Update `TransformComponent` with cached `Matrix4 worldMatrix`, read-only `const` accessors, batched dirty-marking with short-circuiting, mid-batch write resolution, shear detection + one-time `LOG_W`, `OnDetachFromWorld` cleanup, and `PreparedTransformUpdates` matrix/dirty integration.
4. Add unit tests in `CoreTest` (`TransformTest`) and `FrameworkTest` (`ComponentTest`), verify existing `Content`, `Aurora.Adaptor`, `JoltPhysics`, `Animation`, `Particle`, `Weather`, and `Sandbox` test suites, and benchmark eager vs batched performance.
