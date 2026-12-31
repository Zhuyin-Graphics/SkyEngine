# world Specification

## Purpose

Define SkyEngine's object-oriented `World`/`Actor`/`Component` ownership and lifecycle contracts, local-authoritative `TransformComponent` hierarchy propagation, declarative `WorldDesc` construction through `WorldSubSystemRegistry`, domain-neutral cross-DLL `WorldSignal` messaging and `Name`-based topological subsystem tick scheduling, the zero-coupling Framework-to-Content `IWorldAssetLoader` seam, and the render-independent `PVS.Core` conservative potential-visibility culling and serialization subsystem.
## Requirements
### Requirement: Exclusive Actor Ownership, Symmetric Component Lifecycle & Layer Boundaries

`World` SHALL be the sole exclusive owner of its `Actor`s, storing them in a packed dense array with O(1) identity lookup and removal, exposing only non-owning public references, and transferring ownership explicitly on attach/detach (destroying detached actors when no caller retains ownership). `engine/framework/world` SHALL retain an object-oriented component model (leaving data-oriented ECS in `engine/core/ecs` for render/simulation backends) with deterministic per-actor component tick and serialization ordering. Adding or removing a component on a world-attached actor SHALL symmetrically invoke attach/detach hooks before destruction (silent when detached), and `ComponentFactory` SHALL reject unknown or non-constructible type IDs without null dereference. Persisted component data SHALL contain only plain data, `Uuid`, `AssetRef<T>` / `TaggedAssetRef<"...">`, and engine value types (runtime caches non-authoritative and reconstructible; GPU/render state owned render-side), and framework component headers SHALL NOT include adaptor, renderer, or network implementation headers.

#### Scenario: Exclusive Actor ownership, symmetric component hooks, and safe unknown-type rejection

- **WHEN** an `Actor` is attached, queried, detached, and reattached, components are added/removed on attached vs detached actors, and an unregistered or non-constructible component type ID is requested
- **THEN** actor storage stays densely packed with non-owning lookups, attached component removal runs its detach hook before destruction, component tick/save order remains deterministic, and invalid type IDs fail safely without crashing

### Requirement: Visitor-Driven Component/Subsystem Asset Collection & Typed WorldAsset/SceneReflection Persistence

Component and world-subsystem persistent asset reference extraction SHALL operate exclusively via `CollectReflectedAssetReferences` traversing reflected schemas across nested structs and all four composite container families for both strong `AssetRef<T>` and soft `SoftAssetRef<T>` (see `assets` spec). Validation callbacks (`validateData` / `validate`) SHALL remain strictly separate from reference extraction. `phy::ShapeDesc::mesh` SHALL be typed as `TaggedAssetRef<"AuroraMesh">`, `TerrainComponentData` and `VegetationComponentData` SHALL omit unused raw `source` UUID fields, and `Terrain` and `Vegetation` SHALL register persistent schemas and runtime factories in `WorldSubSystemRegistry`. `SceneWorldCompiler` and `WorldAsset` (`ValidateTransient`, `ValidateWorldConfig`, `CaptureWorldAssetSelected`) SHALL extract all reflected component and world-subsystem references uniformly into `WorldAssetData::roots` (including `NavigationSubSystemConfig::navMeshAsset` and all persistent components). `WorldAsset` typed binary persistence SHALL encode `AssetRef<T>` and `SoftAssetRef<T>` under `Kind::ASSET_REF` carrying the deterministic `registeredId` and 16-byte UUID payload, reject mismatched `AssetRef` type IDs on decode, and resolve sequence elements via `ResolveContainerValueTypeInfo`. `SceneReflection` and `WorldSource` JSON decoding SHALL accept both `SceneAssetRef` (`{"$asset": "..."}`) and plain UUID/logical-path strings for `AssetRef<T>`/`SoftAssetRef<T>`, while `SceneReflection` writes them via `SceneAssetRef` keeping non-asset `Uuid` fields distinct.

#### Scenario: Universal reflection extraction captures all component and subsystem asset roots without manual collectors

- **WHEN** a layered or flat `.world` containing `SkeletalMeshComponent`, `LodGroupComponent`, `EnvironmentComponent`, `AnimationComponent`, `AudioSourceComponent`, `AudioCueBankComponent`, `SoftBodyComponent`, `PhysicsBodyComponent` (`ShapeDesc::mesh`), and `"Navigation"` subsystem (`NavigationSubSystemConfig::navMeshAsset`) is compiled and validated
- **THEN** `CollectReflectedAssetReferences` discovers every active component and world-subsystem asset reference automatically into `WorldAssetData::roots` with zero handwritten `PersistentReferenceCollector` callbacks, and `WorldAsset` rejects mismatched `AssetRef`/`SoftAssetRef` `registeredId` values on decode

### Requirement: Local-Authoritative Transform Hierarchy & Change Propagation

`TransformComponent` SHALL treat its local transform as the serialized authoritative source of truth and derive its world transform as `parent world * local` without compounding across repeated local updates. Resolving hierarchy on load SHALL preserve every component's serialized local transform, modifying an ancestor transform SHALL recursively recompute all descendants' world transforms, and reparenting SHALL support both preserving local transform and recomputing local transform to preserve world transform while reporting the previous parent to parent-changed listeners.

#### Scenario: Transform derivation, descendant propagation, and world-preserving reparenting

- **WHEN** a parent `TransformComponent` moves, a child's local transform is updated repeatedly, and the child is reparented with world-transform preservation
- **THEN** repeated local sets never compound, descendant world transforms update recursively, reparenting keeps the child's world transform unchanged by recomputing local transform, and the prior parent is reported

### Requirement: Declarative WorldSubSystemRegistry & Framework-Content Loading Boundary

Cross-DLL `Singleton<WorldSubSystemRegistry>` SHALL register and query subsystem factories and persistent schemas thread-safely (protected by `std::shared_mutex`, storing immutable `WorldSubSystemRegistrationPtr` (`std::shared_ptr<const WorldSubSystemRegistration>`) entries and returning `WorldSubSystemRegistrationPtr` from `GetRegistration` and `GetPersistentSchema` with zero raw-pointer exposure so concurrent `Unregister`/`Clear` never causes use-after-free on worker-thread readers, with shared `RegisterConfiglessPersistentSchema(Name)`, `RegisterPersistentSchema<ConfigT>(Name, validator, allowEmpty)`, `RegisterConfiglessWithSchema(Name, factory)`, and `RegisterWithSchema<ConfigT>(Name, factory)` helpers ensuring consistent `allowEmpty` validation parity between headless `World` cooking and runtime `World::Build` across all domain subsystem modules) under stable names with optional reflected config types, default config instances, and validators (re-registration overrides with logging; rejected configs assert in debug/develop builds and skip with logged reasons in release builds). `World` SHALL support declarative construction from `WorldDesc` (instantiating and attaching enabled subsystems in declared order alongside manual attach) while Sandbox's project-level `WorldConfigPanel` inspects and edits reflected subsystem configs via `ReflectedFormView` and persists them with the project/world document rather than user `Preferences`. `Framework` SHALL retain `World`/`Actor`/`Component` and generic assembly without including or linking `Content` implementations, consuming `IWorldAssetLoader` (`LoadWorldAsset`) published and revoked symmetrically by `Content.World` during `Init`/`Shutdown` (preserving any prior valid `World` on load failure and rejecting competing loader owners).

#### Scenario: Declarative WorldDesc construction and Framework-side loading via IWorldAssetLoader

- **WHEN** a `World` is built from `WorldDesc` or loaded through `LoadWorldAsset` while `Content.World` is active, and project-level subsystem settings are edited in Sandbox
- **THEN** enabled subsystems instantiate in declared order with validated configs, `Framework` invokes `IWorldAssetLoader` without linking `Content`, failed loads preserve the caller's existing `World`, and Sandbox persists subsystem overrides in the world/project document

### Requirement: Render-Independent PVS Coordinate Math, Hysteresis Streaming & Fail-Safe Visibility

`PVS.Core` (`plugins/pvs`) SHALL map world positions to cells and sectors via `PVSConfig` using floor division (correct for negative coordinates and exact round-trip through cell world minimums). `PVSLoader` SHALL stream sectors around the viewer using separate load and larger unload Chebyshev radii to prevent boundary thrashing while recording missing sector files without aborting updates. Visibility queries SHALL read loaded containing and neighbor sectors, return safe reference-counted (`CounterPtr`) view data even when uninitialized, reject reserved invalid object IDs, and fail safe by treating any object with unavailable sector/cell/bitset data as visible rather than culled.

#### Scenario: Negative-coordinate floor mapping, hysteresis streaming, and fail-safe neighbor queries

- **WHEN** a viewer oscillates across a negative-coordinate sector boundary, queries objects inside loaded neighbor or missing sectors, and moves beyond `loadRadius + unloadMargin`
- **THEN** floor-based coordinates round-trip accurately, sectors inside the hysteresis band stay loaded while distant sectors unload, valid cleared bits cull objects, and missing or out-of-range visibility data fails safe as visible

### Requirement: Core-Owned PVS Serialization & Plugin Build Hygiene

`PVS.Core` (`plugins/pvs`) SHALL provide cross-platform (desktop and mobile, no `SKY_MOBILE` exclusion) coordinate math, hysteresis streaming, fail-safe visibility queries, and bounds-validated `PVSConfig` / `PVSSector` v1 serialization (validating version, `chunkSize`, cell/chunk counts, and remaining stream bytes before allocation without clobbering caller output on error) through abstract `IPVSSectorProvider`/`IPVSSectorWriter` without accessing `AssetDataBase::GetWorkSpaceFs()` or depending on render, Aurora RHI, or editor layers. `PVS.Metadata` (`PVS.Assets.Static` / `PVS.Metadata`) SHALL own the `SPRD v3` `PVSAsset` (`ASSET_TYPE = "PVS"`, magic `SPVS`, version `1`, storing `PVSConfig` + `cellDataSize` + sorted sector Bulk index in Header and per-sector serialized `PVSSector` blobs in Bulk) and `AssetPVSSectorProvider` guarding `asset->IsLoaded()` and reading sectors on demand via `AssetBase::ReadBulk`, while `PVS.Builder` (gated by `SKY_DEVELOP`) SHALL validate `.pvs` source bounds (checked 64-bit integer arithmetic and finite floating-point config parameters) fail-closed before cooking into `PVSAsset` products.

#### Scenario: Bulk-backed PVSAsset streams sectors without workspace filesystem access

- **WHEN** `PVS.Builder` cooks a `.pvs` source into an `SPRD v3` `PVSAsset` and `PVSLoader` streams sectors through `AssetPVSSectorProvider` under `AssetLoadPolicy::ProductsOnly` (including corrupt sector bounds tests)
- **THEN** sector payloads live exclusively in Bulk and load on demand via `ReadBulk` with zero `AssetDataBase::GetWorkSpaceFs()` access, `PVSSector::Load` rejects truncated/oversized inputs cleanly without clobbering prior output, and `PVS.Core`/`PVSTest` build headlessly without render or editor dependencies

### Requirement: Domain-Neutral Cross-DLL WorldSignal Bus & Name-Based Subsystem Tick Scheduling

`engine/framework` SHALL provide a minimal, domain-neutral `WorldSignal` envelope (`world`, `actor`, `source`, `name`, `depth`, open-ended `Name`-keyed `WorldSignalParam` attributes via cross-DLL value `WorldSignalValue`, and optional typed `Any payload`), `IWorldSignalListener` / `WorldSignalEvent = Event<IWorldSignalListener>` keyed by `World *`, and `World::DispatchSignal(WorldSignal)` enforcing bounded re-entrancy (`<= MAX_WORLD_SIGNAL_DEPTH`) without hardcoding domain-specific enums or fields in `engine/framework`. `IWorldSubSystem` SHALL expose `GetTickSchedule()` returning `WorldSubSystemSchedule` (`group`, soft `runAfter`/`runBefore` `Name` lists matching registered subsystem or group names, and tiebreaker `order`) plus `PostTick(float)` with backward-compatible defaults, and `World::Tick` SHALL execute `PreTick`, `Tick`, and `PostTick` in deterministic Kahn topological order with `(order, name)` tiebreaking (ignoring missing referenced names and deterministically breaking cycles with a warning).

#### Scenario: Topological Name-based tick scheduling and re-entrancy-bounded WorldSignal delivery

- **WHEN** subsystems declaring `group`/`runAfter`/`runBefore` constraints (e.g. `Animation` in `"Pose"`, `Particle` in `"Effect"` after `"Pose"`, `Audio` in `"Presentation"` after `"Pose"` and `"Effect"`) attach in arbitrary order and dispatch chained `WorldSignal`s including an unbounded recursive listener
- **THEN** `World::Tick` executes subsystems deterministically (`Animation -> Particle -> Audio`), listeners bound to that `World` receive signals in dispatch order with incremented `depth`, and recursive dispatches exceeding `MAX_WORLD_SIGNAL_DEPTH` are rejected cleanly without crashing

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

