## Why

`TransformComponent` previously recomputed the entire descendant subtree and broadcast `ITransformEvent` on every individual `SetLocal*`/`SetWorld*` call, and derived `GetWorldMatrix()` on every read from `data.global.ToMatrix()`, where `Transform::operator*` composes scale component-wise and loses affine shear when a rotated child inherits non-uniform parent scale.

Naive read-time lazy evaluation (mutating `mutable` dirty flags and caches inside `const GetWorldTransform()` / `const GetWorldMatrix()`) introduces data races under concurrent multi-threaded reads (e.g., parallel visibility culling, render extraction, animation/particle evaluation). Instead, SkyEngine needs a **multithread-safe batched/deferred transform update model** paired with an **exact cached affine `Matrix4` world matrix** and an explicit non-uniform-scale policy.

## What Changes

- Add explicit batched transform update scopes on `World` (`World::BeginTransformBatch()`, `World::EndTransformBatch()`, `ScopedTransformBatch`, `World::FlushDirtyTransforms()`, `World::HasDirtyTransforms()`, `World::IsTransformBatchActive()`, `World::GetTransformRecomputeCount()`), with O(1) fast-path phase-boundary flushes in `World::Tick`.
- Keep `const TransformComponent::GetWorldTransform() const noexcept` and `const TransformComponent::GetWorldMatrix() const noexcept` strictly read-only (zero `mutable` state, zero writes on read) so concurrent multi-threaded reads are lock-free and race-free.
- Coalesce repeated writes and descendant propagation inside active transform batches into a single top-down resolve pass and a single coalesced `ITransformEvent` delivery per affected actor on flush; outside a batch, preserve eager single-write behavior so ad-hoc mutations remain immediately visible.
- Cache exact affine `Matrix4 worldMatrix = parent->worldMatrix * data.local.ToMatrix()` in `TransformComponent` (and in `PreparedTransformUpdates`), preserving shear under non-uniform parent scale while keeping `GetWorldTransform()` as a TRS approximation.
- Add `Transform::HasNonUniformScale` and `Transform::WouldShear`, expose `TransformComponent::HasShearedWorldMatrix()`, emit a one-time diagnostic warning (`LOG_W`) when a node enters a sheared state, and make `Matrix4::Identity()` thread-safe (`static const`).
- Keep `World::dirtyTransforms` free of dangling pointers across component detach, actor detach, destruction, and `World::Reset()`.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `world`: multithread-safe batched transform propagation, read-only `GetWorldTransform`/`GetWorldMatrix` with exact cached affine `Matrix4`, phase-boundary transform flushing, and non-uniform scale shear detection/policy.

## Impact

- Code:
  - `engine/core/include/core/math/Transform.h`
  - `engine/core/include/core/math/Matrix4.inl`
  - `engine/framework/include/framework/world/World.h`
  - `engine/framework/src/world/World.cpp`
  - `engine/framework/include/framework/world/TransformComponent.h`
  - `engine/framework/src/world/TransformComponent.cpp`
- Tests:
  - `engine/core/test/TransformTest.cpp` (non-uniform scale / shear detection and exact affine matrix composition)
  - `engine/framework/test/ComponentTest.cpp` (nested batch coalescing, world setters & reparent/detach mid-batch, `World::Tick` flush + concurrent multi-threaded reads, exact sheared `GetWorldMatrix()`, `PreparedTransformUpdates` integration)
- Depends on `harden-framework-components` (completed baseline).
