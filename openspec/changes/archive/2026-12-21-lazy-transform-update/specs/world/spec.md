## ADDED Requirements

### Requirement: Multithread-Safe Read-Only World Transform Accessors

`TransformComponent::GetWorldTransform() const` and `TransformComponent::GetWorldMatrix() const` SHALL perform zero internal state mutations (no `mutable` caches or write-on-read lazy resolution), making concurrent multi-threaded reads lock-free and data-race-free outside active writes or after `World::FlushDirtyTransforms()`. `Matrix4::Identity()` SHALL be initialized once as an immutable constant safe for concurrent reads.

#### Scenario: Concurrent multi-threaded readers observe consistent world transforms after flush

- **WHEN** multiple transforms in a hierarchy are mutated inside a batch, `World::FlushDirtyTransforms()` or `World::Tick()` completes, and multiple worker threads concurrently invoke `GetWorldTransform()` and `GetWorldMatrix()` across the hierarchy
- **THEN** all readers SHALL observe exact, consistent world transforms and matrices with zero data races or internal mutations

### Requirement: Scoped Batched Transform Coalescing & Phase-Boundary Flush

`World` SHALL provide `ScopedTransformBatch` (`BeginTransformBatch`/`EndTransformBatch`, supporting nested scopes) and `FlushDirtyTransforms()` so repeated local/world writes inside an active batch mark affected subtrees dirty with short-circuiting rather than eagerly recomputing matrices or firing events on every write. Exiting the outermost batch or reaching a `World::Tick` phase boundary SHALL resolve all dirty subtrees strictly top-down once per node and then deliver at most one coalesced `ITransformEvent::OnTransformChanged` per affected live actor with current world/local transforms. Outside an active batch, individual writes SHALL remain immediately resolved and visible.

#### Scenario: Nested batch coalesces repeated writes and events

- **WHEN** an ancestor and descendant transform are written repeatedly inside nested `ScopedTransformBatch` scopes and the outer scope exits
- **THEN** no world recomputation or `ITransformEvent` occurs before the outermost scope exits, each affected node recomputes once upon flush, and `ITransformEvent` fires once per node in parent-before-child order with the final non-compounded transform

#### Scenario: Mid-batch world setters, reparenting, and actor detach preserve invariants

- **WHEN** a transform inside an active batch invokes `SetWorld*`, world-preserving `SetParent`, or is detached/destroyed before flush
- **THEN** ancestor chains required by write derivations resolve without losing pending sibling updates or parent notifications, detached actors retain clean resolved world transforms, and `World::FlushDirtyTransforms()` encounters no dangling entries

### Requirement: Exact Cached Affine World Matrix & Non-Uniform Scale Policy

`TransformComponent` SHALL cache an exact affine `Matrix4` world matrix computed top-down as `parent->worldMatrix * local.ToMatrix()` (including through `PreparedTransformUpdates::Commit()`), preserving shear and rotated non-uniform parent scale accurately in `GetWorldMatrix()` while documenting `Transform::operator*` and `GetWorldTransform()` as TRS approximations. `Transform::HasNonUniformScale` and `Transform::WouldShear` SHALL detect non-commuting parent scale and child rotation, `TransformComponent::HasShearedWorldMatrix()` SHALL report whether the cached world matrix is sheared, and entering a sheared state SHALL emit a one-time diagnostic warning rather than failing silently.

#### Scenario: Non-uniform parent scale under child rotation preserves exact affine matrix and flags shear

- **WHEN** a parent transform has non-uniform scale (e.g., `(2, 1, 1)`) and a child applies a rotation mixing unequal scale axes (e.g., 90 degrees or 45 degrees around Y)
- **THEN** `Transform::WouldShear` SHALL return true, `child->HasShearedWorldMatrix()` and its descendants SHALL report true, `GetWorldMatrix()` SHALL equal exact `parent.ToMatrix() * child.ToMatrix()` (preserving shear and axis scaling), and restoring uniform parent scale SHALL clear `HasShearedWorldMatrix()`
