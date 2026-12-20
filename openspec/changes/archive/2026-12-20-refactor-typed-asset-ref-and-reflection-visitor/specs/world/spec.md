## MODIFIED Requirements

### Requirement: Exclusive Actor Ownership, Symmetric Component Lifecycle & Layer Boundaries

`World` SHALL be the sole exclusive owner of its `Actor`s, storing them in a packed dense array with O(1) identity lookup and removal, exposing only non-owning public references, and transferring ownership explicitly on attach/detach (destroying detached actors when no caller retains ownership). `engine/framework/world` SHALL retain an object-oriented component model (leaving data-oriented ECS in `engine/core/ecs` for render/simulation backends) with deterministic per-actor component tick and serialization ordering. Adding or removing a component on a world-attached actor SHALL symmetrically invoke attach/detach hooks before destruction (silent when detached), and `ComponentFactory` SHALL reject unknown or non-constructible type IDs without null dereference. Persisted component data SHALL contain only plain data, `Uuid`, `AssetRef<T>` / `TaggedAssetRef<"...">`, and engine value types (runtime caches non-authoritative and reconstructible; GPU/render state owned render-side), and framework component headers SHALL NOT include adaptor, renderer, or network implementation headers.

#### Scenario: Exclusive Actor ownership, symmetric component hooks, and safe unknown-type rejection

- **WHEN** an `Actor` is attached, queried, detached, and reattached, components are added/removed on attached vs detached actors, and an unregistered or non-constructible component type ID is requested
- **THEN** actor storage stays densely packed with non-owning lookups, attached component removal runs its detach hook before destruction, component tick/save order remains deterministic, and invalid type IDs fail safely without crashing

## ADDED Requirements

### Requirement: Visitor-driven component and subsystem asset reference collection

Default component and world-subsystem persistent asset reference collection SHALL traverse persisted reflected structs through the unified `ReflectionVisitor` (`CollectReflectedAssetReferences`), automatically extracting every valid `AssetRef<T>` / `TaggedAssetRef<"...">` leaf across nested structs and all four composite container families without requiring per-component boilerplate. Components and subsystems with genuinely conditional dependency rules (such as `PhysicsBodyComponent` switching between `collisionAsset` and triangle-mesh shapes via `PhysicsShapeSource`) SHALL retain explicit virtual or callback override hooks. Legacy raw-`Uuid` crawling driven by `CommonPropertyKey::ASSET_TYPE` SHALL be removed.

#### Scenario: Default component collection discovers nested and container AssetRefs automatically
- **WHEN** a component's persisted data struct declares `AssetRef<T>` fields directly, inside nested structs, or inside `std::vector` / `std::array` / `std::optional` / `std::map` without overriding `CollectAssetReferences`
- **THEN** both `ComponentBase::CollectAssetReferences` and `ComponentFactory`'s default persistent asset collector SHALL return every valid `(Uuid, assetType)` pair and ignore non-asset `Uuid` fields (such as actor references)

#### Scenario: Conditional component override still controls active dependencies
- **WHEN** `PhysicsBodyComponent` has `shapeSource == PhysicsShapeSource::Asset` and also holds a stale mesh reference in `shape.mesh`
- **THEN** its explicit override SHALL emit only `materialAsset` and `collisionAsset` and SHALL NOT emit the inactive `shape.mesh`

#### Scenario: Subsystem schema reuses canonical reflection collector helper
- **WHEN** a `WorldSubSystem` with a reflected config struct containing `AssetRef<T>` binds `WorldSubSystemRegistry`'s reflection collector helper or `CollectReflectedAssetReferences`
- **THEN** `WorldAsset` and `SceneWorldCompiler` SHALL collect and validate its referenced asset closure without hand-written per-field extraction code

### Requirement: Typed AssetRef persistence in cooked WorldAsset and layered SceneReflection

`WorldAsset` typed binary serialization SHALL add `Kind::ASSET_REF` carrying the deterministic `AssetRef<T>` `registeredId` and 16-byte UUID payload, SHALL reject mismatched `AssetRef` type IDs on decode, and SHALL resolve sequence element types directly from `ContainerInfo::valueTypeInfo` so `std::vector<AssetRef<T>>` persists without `SerializationContext` registration. `SceneReflection` and `WorldSource` JSON decoding SHALL accept both `SceneAssetRef` (`{"$asset": "..."}`) and plain UUID or logical-path strings when decoding `AssetRef<T>`, and `SceneReflection` SHALL serialize `AssetRef<T>` values as `SceneAssetRef` (`{"$asset": formattedPathOrUuid}`) while keeping non-asset `Uuid` fields distinct from asset references.

#### Scenario: WorldAsset rejects mismatched AssetRef schema types
- **WHEN** a cooked `.world` binary record tagged `Kind::ASSET_REF` with `registeredId` for `AssetRef<AudioClip>` is decoded against a schema expecting `AssetRef<Mesh>`
- **THEN** `WorldAsset` decoding SHALL fail explicitly with a schema mismatch error

#### Scenario: Layered scene round-trips AssetRef and supports legacy path or UUID strings
- **WHEN** a `.layer.world` document provides an `AssetRef<T>` field as `{"$asset": "audio/boom.wav"}` or as a raw UUID string
- **THEN** `SceneReflection` SHALL resolve and load the `AssetRef<T>` identically, and writing it back SHALL format it via `SceneAssetRef` with `options.formatAssetRef`

#### Scenario: Sequence of AssetRef persists through cooked WorldAsset
- **WHEN** a component persists `std::vector<AssetRef<T>>` (for example material slots or audio cue entries) into a cooked `.world` product and reloads it
- **THEN** all element UUIDs and order SHALL be preserved without registering `AssetRef<T>` in `SerializationContext`
