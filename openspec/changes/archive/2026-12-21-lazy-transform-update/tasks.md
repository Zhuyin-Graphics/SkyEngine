## 1. Core Math Scale Policy & Thread-Safe Identity

- [x] 1.1 Make `Matrix4::Identity()` thread-safe (`static const Matrix4`) in `engine/core/include/core/math/Matrix4.inl`.
- [x] 1.2 Add `Transform::HasNonUniformScale` and `Transform::WouldShear` and document TRS vs exact affine `Matrix4` composition in `engine/core/include/core/math/Transform.h`.

## 2. World Batched Transform Queue & Phase Sync

- [x] 2.1 Add `ScopedTransformBatch`, `BeginTransformBatch`/`EndTransformBatch`, `IsTransformBatchActive`, `HasDirtyTransforms`, `FlushDirtyTransforms`, and `GetTransformRecomputeCount` to `World`.
- [x] 2.2 Implement O(1) swap-remove dirty-queue registration/unregistration and teardown safety in `World::~World()` and `World::Reset()`.
- [x] 2.3 Add O(1) `FlushDirtyTransforms()` sync points at `World::Tick` phase boundaries.

## 3. Multithread-Safe TransformComponent & Cached Exact Matrix4

- [x] 3.1 Cache exact affine `Matrix4 worldMatrix` (`parent->worldMatrix * local.ToMatrix()`) and expose pure read-only `const Matrix4 &GetWorldMatrix() const noexcept` and `const Transform &GetWorldTransform() const noexcept` with zero `mutable` state.
- [x] 3.2 Implement short-circuiting `MarkSubtreeDirty`, mid-batch ancestor resolution (`ResolveChainForWrite`) for `SetWorld*`/`SetParent`, leaf fast-path eager updates outside batches, and safe incarnation-checked notification dispatch.
- [x] 3.3 Track `HasShearedWorldMatrix()` and emit a one-time `LOG_W` diagnostic on transition into a sheared world matrix.
- [x] 3.4 Implement `OnDetachFromWorld()` and `~TransformComponent()` dirty-queue cleanup and detached transform resolution.
- [x] 3.5 Integrate `PreparedTransformUpdates` with `worldDirty` checks and exact `afterWorldMatrix`/`afterSheared` topological computation.

## 4. Tests & Benchmark

- [x] 4.1 Add `TransformTest` unit tests for `HasNonUniformScale`, `WouldShear`, and exact affine shear composition.
- [x] 4.2 Add `ComponentTest` unit tests for nested `ScopedTransformBatch` coalescing, mid-batch world setters/reparent/detach, `World::Tick` flush + concurrent multi-threaded reads, sheared `GetWorldMatrix()`, and `PreparedTransformUpdates`.
- [x] 4.3 Run Release `/O2` microbenchmark comparing eager vs `ScopedTransformBatch` repeated hierarchy writes.

## 5. Verification

- [x] 5.1 Build and run `CoreTest`, `FrameworkTest`, `Content.AssetsTest`, `Content.EditorTest`, `Aurora.AdaptorTest`, `JoltPhysicsTest`, and dependent world/editor test suites.
- [x] 5.2 Validate OpenSpec change strictly (`openspec validate lazy-transform-update --strict --no-interactive`).
- [x] 5.3 Audit all modified files against SkyEngine coding rules (ASCII-only, no exceptions/RTTI, header/comment hygiene).
