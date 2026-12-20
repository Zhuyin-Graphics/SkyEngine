## Context

SkyEngine currently models persisted asset references across components, world subsystems, and asset data structs as raw `sky::Uuid` fields annotated separately during reflection registration with `.Property(CommonPropertyKey::ASSET_TYPE, Any(std::string("...")))` (58 call sites across `Animation`, `Audio`, `Aurora`, `Particle`, `Weather`, `Jolt`, `Recast`, `SoftBody`, `Terrain`, `Vegetation`, `Sandbox`, and `MCP`).

To harvest asset dependencies for cooking, world validation, and streaming preloading, `engine/framework/src/world/Component.cpp` runs an ad-hoc recursive crawler (`CollectReflectedAssetReferences`) that inspects `CommonPropertyKey::ASSET_TYPE` on each `TypeMemberNode` and traverses `sequenceView`, `fixedArrayView`, and `optionalView` (silently omitting `associativeView`). Meanwhile, four other subsystems implement their own independent reflection traversal loops:
- `engine/framework/src/serialization/BinaryArchive.cpp`
- `engine/framework/src/serialization/JsonArchive.cpp`
- `engine/content/assets/src/WorldAsset.cpp` (`ReadValue` / `CaptureValue` / `JsonValue`)
- `engine/content/assets/src/scene/SceneReflection.cpp` (`ReflectedValueToSceneValue` / `SceneValueToReflectedValue`)

Additionally:
- `engine/sandbox/core/src/property/{PropertyDescriptor.cpp,PropertyEditor.cpp}` and `engine/sandbox/widgets/src/AssetReflectedWidget.cpp` assume asset references are raw `Uuid`s flagged by `CommonPropertyKey::ASSET_TYPE`, and `PropertyDescriptor::GetElementType()` requires a `SerializationContext` `TypeNode` for sequence elements.
- `engine/animation/editor/src/GraphProperties.cpp` reuses `CommonPropertyKey::ASSET_TYPE` for non-asset internal graph identifiers (`"GraphParameter"`, `"GraphState"`, `"GraphNode"`, `"GraphTransition"`), conflating UI-only pickers with real cooked asset dependencies.
- `engine/particle/core`, `engine/animation/core`, and `engine/audio/core` depend strictly on `Core` (not `Framework` or `Aurora`), and `engine/animation/assets` references `"AuroraSkeleton"` / `"AuroraMesh"` / `"AuroraMaterial"` without linking `Aurora`.

Note on scope boundaries: `openspec/changes/archive/2026-12-20-refactor-asset-dependency-semantics` already decoupled `SPRD v2` cooked product header dependencies from single-asset `LoadAsset` vs explicit `LoadAssetClosure` loading, and `openspec/changes/fix-asset-reference-boundaries` owns mount-qualified source identity and fallback materials. This change operates strictly on C++ asset-reference typing, runtime RTTI metadata, reflection traversal/serialization, editor/MCP binding, and persisted schema migration—preserving `SPRD v2` and `LoadAssetClosure` semantics untouched.

## Goals / Non-Goals

**Goals:**
1. Keep `engine/core` free of asset-domain concepts by exposing a generic RTTI `TypeExtension` / `TypeExtensionTraits<T>` hook in `engine/core/type/`, and place first-class 16-byte standard-layout POD `sky::AssetRef<T>` (plus decoupled compile-time `sky::TaggedAssetRef<"AssetType">`, unified `AssetTraits<T>`, `AssetRefInfo`, and `GetAssetRefInfo()`) in `engine/framework/include/framework/asset/AssetRef.h`.
2. Move particle authoring descriptors (`ParticleSystemDesc.h`) and `ParticleCompiler` to `engine/particle/assets` (`Particle.Assets.Static`) so `engine/particle/core` (`Particle`) remains pure `Core`-only runtime simulation (`ParticleCompiled`, `ParticlePool`, `ParticleKernels`).
3. Unify reflection type classification (`ClassifyReflectedType`), container element/key `TypeInfoRT` resolution, and const/mutable object traversal (`ReflectionVisitor` / `VisitReflectedValue` / `VisitReflectedObject`) in `engine/framework`, replacing the ad-hoc `CollectReflectedAssetReferences` crawler and supporting all four composite container families (`sequence`, `fixedArray`, `optional`, `associative`).
4. Keep binary/JSON wire compatibility for existing non-world asset payloads (`BinaryArchive` = 16 raw UUID bytes, `JsonArchive` = UUID string) and backward-compatible scene decoding (`SceneReflection` and `WorldSource` JSON accept both `{"$asset": "..."}` and plain UUID/path strings).
5. Support `AssetRef<T>` and `std::vector<AssetRef<T>>` cleanly in `WorldAsset`, `SceneReflection`, Sandbox Inspector (`PropertyDescriptor`, `PropertyEditorRegistry`, `AssetReflectedWidget`), `McpSchemaBuilder`, `AssetManager`, and `AsyncAssetSlot<T>`.
6. Migrate all persisted component and world-subsystem data structs across the repository to `AssetRef<T>` / `TaggedAssetRef<"...">`, separate non-asset editor pickers (`GraphProperties`) onto explicit editor hints, and retire legacy raw-`Uuid` `ASSET_TYPE` dependency crawling.

**Non-Goals:**
- Introducing smart-pointer runtime residency or GC ownership inside `AssetRef<T>` (like UE `TObjectPtr<T>` or Unity `PPtr` auto-loading); persisted component structs remain logic-only POD data, while runtime async residency stays explicit in `AsyncAssetSlot<T>` / `AssetManager::LoadAssetClosure`.
- Modifying `SPRD v2` header format, `SPDI v1` `product.idx`, `AssetProductBundle`, or `LoadAsset` / `LoadAssetClosure` runtime semantics.
- Replacing stream-driven deserializer loops (`BinaryInputArchive`, `JsonInputArchive`, `WorldAsset::ReadValue`, `SceneReflection::ReadValue`) with awkward push callbacks; deserializers share `ClassifyReflectedType`, `ResolveContainerValueTypeInfo` / `ResolveContainerKeyTypeInfo`, `MakeDefaultAny`, and `AssetRefInfo` while keeping input-driven control flow and sparse-layer semantics.
- Converting non-asset identifiers (Actor UUIDs like `TransformComponentData::parent` or `AttachmentComponentData::targetActor`, cell IDs, graph node/state IDs) into `AssetRef<T>`.

## Decisions

### Decision 1: Place `AssetRef<T>` and Unified `AssetTraits<T>` in `engine/framework/asset/AssetRef.h` with a Domain-Agnostic `Core` RTTI Hook

**Choice**:
- Keep `engine/core` purely generic: `FixedString<N>` (`engine/core/include/core/util/FixedString.h`), `Uuid::IsCanonicalString` / `TryParseCanonical`, and a generic `TypeExtension { Uuid kind; const void *data = nullptr; }` + `TypeExtensionTraits<T>` customization point in `engine/core/include/core/type/{Rtti.h,TypeInfoObj.h}`.
- Define `AssetRefBase`, `AssetTag<FixedString>`, unified `AssetTraits<T>` (with `AssetTraits<AssetTag<Name>>` specialization, eliminating any separate `AssetRefTraits` bridge), `AssetRef<T>`, `TaggedAssetRef<Name>`, `AssetRefInfo`, `GetAssetRefInfo(const TypeInfoRT *)`, and `TypeExtensionTraits<AssetRef<T>>` in `engine/framework/include/framework/asset/AssetRef.h`.
- Move `ParticleSystemDesc.h`, `ParticleCompiler.h/.cpp`, and `MakeParticleEmitterPreset` from `engine/particle/core` to `engine/particle/assets` (`Particle.Assets.Static`, preserving `<particle/ParticleSystemDesc.h>` and `<particle/ParticleCompiler.h>` include paths), while splitting `CompiledParticleSystem` runtime hashing/validation into `engine/particle/core/src/ParticleCompiled.cpp` so `Particle` remains pure `Core`-only simulation.

**Why**:
- Eliminates all asset-domain concepts from `engine/core` (`core/` stays pure math/memory/type/util/archive/ecs foundation).
- Eliminates dual trait boilerplate (`AssetRefTraits` + `AssetTraits` bridge) by unifying directly on `AssetTraits<T>` in `framework/asset/AssetRef.h`.
- Separates authoring schemas (`ParticleSystemDesc` with `TaggedAssetRef`) cleanly into `engine/particle/assets` while keeping `engine/particle/core` strictly `Core`-only.

### Decision 2: Generic `TypeExtension` Hook + Deterministic UUID v5 `registeredId` on `TypeInfoRT`

**Choice**: Mirror `ContainerTraits<T>` in `engine/core/include/core/type/Rtti.h` and `TypeInfoObj.h`:
- Add `struct TypeExtension { Uuid kind; const void *data = nullptr; };` and `template <typename T, typename Enable = void> struct TypeExtensionTraits { static constexpr bool HAS_EXTENSION = false; };` to `Rtti.h`.
- In `TypeInfoObj<T>::CreateInfo`, when `TypeExtensionTraits<T>::HAS_EXTENSION` is true, populate `TypeInfoRT::extension`, `ownedName = TypeExtensionTraits<T>::DefaultName()`, and `registeredId = TypeExtensionTraits<T>::DefaultRegisteredId()`.
- In `framework/asset/AssetRef.h`, specialize `TypeExtensionTraits<AssetRef<T>>` using `ASSET_REF_EXTENSION_KIND`, `AssetRefInfo{AssetTraits<T>::ASSET_TYPE, readUuid, writeUuid}`, `"AssetRef<" + assetType + ">"`, and `MakeAssetRefTypeId(assetType)`. Consumers query via `GetAssetRefInfo(info)`.

**Why**:
- Zero per-asset `SerializationContext::Register<AssetRef<T>>()` boilerplate and zero risk of duplicate reflection registration across DLLs (`AGENTS.md`: single metadata owner, no idempotent guards).
- `TypeInfo<TaggedAssetRef<"AuroraSkeleton">>::RegisteredId()` and `TypeInfo<AssetRef<aurora::Skeleton>>::RegisteredId()` produce the exact same deterministic cross-DLL `registeredId` and identical 16-byte standard-layout `AssetRefBase` storage.
- `Core` never mentions `Asset`, and future framework semantic types can reuse the exact same `TypeExtensionTraits<T>` hook cleanly.

### Decision 3: Split Canonical `ClassifyReflectedType` + Unified `ReflectionVisitor` from Stream-Driven Deserializers

**Choice**: Introduce `engine/framework/include/framework/serialization/ReflectionVisitor.h` (and `.cpp`) providing:
1. **Single type-classification & helper layer** shared by Visitor, `BinaryArchive`, `JsonArchive`, `WorldAsset`, `SceneReflection`, Inspector, and MCP:
   - `enum class ReflectedTypeKind : uint8_t { AssetRef, Uuid, Scalar, String, Name, Math, Enum, Any, Sequence, FixedArray, Optional, Associative, Struct, Unsupported, END };`
   - `ReflectedTypeKind ClassifyReflectedType(const TypeInfoRT *info);`
   - `const TypeInfoRT *ResolveContainerValueTypeInfo(const ContainerInfo *container);` (prefers `container->valueTypeInfo`, falls back to `GetTypeNode(container->GetValueTypeId())->info`).
   - `const TypeInfoRT *ResolveContainerKeyTypeInfo(const ContainerInfo *container);` (prefers `container->keyTypeInfo`, falls back to `GetTypeNode(container->GetKeyTypeId())->info`).
   - Shared `MakeDefaultReflectedAny(const TypeInfoRT *)` and `AssignReflectedValue(const TypeInfoRT *, void *src, void *dst)` removing duplicated anonymous helpers in `BinaryArchive.cpp`, `JsonArchive.cpp`, and `SceneReflection.cpp`.
2. **Unified const & mutable object traversal** (`VisitReflectedValue` / `VisitReflectedObject` with `MAX_REFLECTION_DEPTH = 32`):
   - Walks `AssetRef`, `Enum`, `Scalar`/`String`/`Name`/`Uuid`/`Math`/`Any` leaves, nested `Struct`s (using `addressFn` when available, else `getterConstFn` + optional `setterFn`/`valueChangedFn` writeback in mutable mode), and all four container kinds (`sequenceView`, `fixedArrayView`, `optionalView`, `associativeView`, keeping set/map keys `const`).
   - `CollectReflectedAssetReferences(const TypeInfoRT *, const void *, std::vector<AssetProductReference> &)` and `RemapReflectedAssetReferences(const TypeInfoRT *, void *, const AssetRefRemapFn &)` are implemented as ~20-line visitors over `VisitReflectedValue`.

**Why**:
- Every read-only or in-place mutation pass (dependency collection, reference remapping, future schema audits) shares a single battle-tested traversal engine that never forgets a container kind (fixing the current `associativeView` blind spot).
- Stream-driven deserializers (`JsonInputArchive`, `BinaryInputArchive`, `WorldAsset::ReadValue`, `SceneReflection::ReadValue`) retain natural input-driven error handling, sparse-field merging, and byte-budget validation while sharing the exact same `ClassifyReflectedType`, `ResolveContainer*TypeInfo`, and `AssetRefInfo` contracts.
- Optional custom `CollectAssetReferences` overrides remain supported on `ComponentBase` / `ComponentFactory` / `WorldSubSystemRegistration` for genuinely conditional schemas (`PhysicsBodyComponent`'s `PhysicsShapeSource` switch).

### Decision 4: Wire-Format Strategy Across Archives, `WorldAsset`, and `SceneReflection`

| Format | Write Behavior for `AssetRef<T>` | Read Behavior for `AssetRef<T>` | Compatibility |
|---|---|---|---|
| `BinaryArchive` | 16 raw UUID bytes (`AssetRefInfo::readUuid`, plus `BinarySerializable`) | 16 raw UUID bytes (`AssetRefInfo::writeUuid`) | 100% byte-identical with legacy `Uuid` binary streams |
| `JsonArchive` | Canonical UUID string (`uuid.ToString()`) | Canonical UUID string (empty string -> nil UUID; malformed -> archive error without mutating target) | 100% compatible with legacy `Uuid` JSON files |
| `WorldAsset` (`.world` binary) | `Kind::ASSET_REF`, `id = type->registeredId` (UUID v5 of `assetType`), `len = 16`, 16 raw UUID bytes | Verifies `tag == Kind::ASSET_REF && id == type->registeredId && len == 16`; sequence elements resolved via `ResolveContainerValueTypeInfo` | Re-cooked cleanly; strictly prevents cross-type binary decode |
| `WorldSource` JSON (`WorldAsset.cpp::JsonValue`) | N/A (read-only into `WorldAsset`) | Accepts UUID string or `{"$asset": "..."}` / logical path (same path/UUID handling as `SceneReflection`) | Zero breaking change to authored `.world` JSON |
| `SceneReflection` (`.layer.world`) | `SceneAssetRef{formattedPathOrUuid}` (formatted via `options.formatAssetRef`) | Accepts both `SceneAssetRef{"$asset": "..."}` and plain UUID/path strings; unresolved non-empty paths fail explicitly | 100% backward-compatible on read; cleaner separation from plain Actor `Uuid` fields |

Note on plain `Uuid` in `SceneReflection`: keep existing plain `Uuid` read acceptance (`SceneAssetRef` or `std::string`) untouched so existing `.layer.world` files with Actor UUIDs (e.g. `TransformComponentData::parent`, `AttachmentComponentData::targetActor`) continue to deserialize identically. On write, plain `Uuid` keeps plain UUID string formatting (or existing behavior if any test specifically asserts `$asset` on non-asset `Uuid` — verify during implementation).

### Decision 5: Inspector, MCP, and Non-Asset Editor Pickers

- **Inspector (`PropertyDescriptor`, `PropertyEditorRegistry`, `AssetReflectedWidget`)**:
  - Update `PropertyDescriptor` to store `const TypeInfoRT *elementTypeInfo` resolved via `ResolveContainerValueTypeInfo(member->info->containerInfo)` so `std::vector<AssetRef<T>>` elements work without a `SerializationContext` `TypeNode`.
  - Update `PropertyEditorRegistry::Resolve` to check `type != nullptr && type->assetRefInfo != nullptr` before generic `InferKind`, automatically setting `control.kind = PropertyEditorKind::Asset` and `control.assetType = std::string(type->assetRefInfo->assetType)` with zero `.Property(CommonPropertyKey::ASSET_TYPE, ...)` tags.
  - Update `AssetReflectedWidget` to read the displayed `Uuid` via `info->assetRefInfo->readUuid(val.Data())` (falling back to `val.GetAsConst<Uuid>()` during transitional steps / for UI-hint pickers) and construct a properly typed `Any` matching `descriptor.GetType()` via `MakeDefaultReflectedAny` + `assetRefInfo->writeUuid` when committing edits through `CommandService`.
- **MCP (`McpSchemaBuilder`)**:
  - Automatically emit `"x-assetType": info->assetRefInfo->assetType` (and `"type": "string", "format": "uuid"`) whenever `info->assetRefInfo != nullptr`.
- **Non-asset editor ID pickers (`engine/animation/editor/src/GraphProperties.cpp`)**:
  - Real asset fields (`GraphProperties::skeleton`, `ClipNodeProperties::clip`) migrate to `TaggedAssetRef<"AuroraSkeleton">` and `AssetRef<AnimationClip>`.
  - Graph-internal IDs (`"GraphParameter"`, `"GraphState"`, `"GraphNode"`, `"GraphTransition"`) stay `Uuid` and move from `CommonPropertyKey::ASSET_TYPE` to explicit `CommonPropertyKey::EDITOR_HINT` (or `EDITOR_KIND` + `EDITOR_HINT`), ensuring they continue to work in the graph editor inspector without ever being mistaken for cooked asset dependencies.

## Risks / Trade-offs

- **[Cross-module asset type string typos in `TaggedAssetRef<"...">`] -> Mitigation**: Keep canonical `constexpr std::string_view` constants in owning engine interface/core headers where practical (e.g., `AUDIO_CLIP_ASSET_TYPE`, `AURORA_MESH_ASSET_TYPE`, `AURORA_SKELETON_ASSET_TYPE`, `AURORA_MATERIAL_ASSET_TYPE`, `AURORA_TEXTURE_ASSET_TYPE`) and add unit tests asserting `AssetRefTraits<TaggedAssetRef<...>>::ASSET_TYPE == AssetTraits<ConcreteType>::ASSET_TYPE` and equal `RegisteredId()` in adaptor tests.
- **[Temporary coexistence during phased module migration] -> Mitigation**: Implement in four clean sequential phases inside this change (Phase 1 Core/Framework primitives -> Phase 2 Visitor/Archives/World/Scene/Inspector/MCP with temporary dual-read fallback for `ASSET_TYPE` -> Phase 3 migrate all 10 modules' persisted structs -> Phase 4 delete the raw-`Uuid` `ASSET_TYPE` dependency fallback and verify zero remaining persisted `ASSET_TYPE` tags). Every phase compiles and passes tests independently.
- **[`SceneReflection` tests asserting `$asset` on raw `Uuid` fields] -> Mitigation**: Check all tests in `engine/content/assets/test/` during Phase 2 before narrowing plain `Uuid` write behavior; preserve backward-compatible decoding for both `$asset` and raw string UUIDs.
- **[Existing `Component` callers passing raw `Uuid` directly to component data fields] -> Mitigation**: Provide an explicit `AssetRef<T>(const Uuid &)` constructor (never implicit from unrelated `AssetRef<U>`) and `AssetRefBase::GetId()` / `explicit operator bool()` / `operator==` with `AssetRef<T>`, making mechanical migration across callers concise and compiler-checked.
- **[Custom `CollectAssetReferences` on `PhysicsBodyComponent` vs default visitor] -> Mitigation**: Migrate `PhysicsBodyComponent`'s fields (`materialAsset`, `collisionAsset`, `ShapeDesc::mesh`) to `AssetRef<...>` so Inspector/MCP/WorldAsset/SceneReflection get full typing automatically, while keeping `PhysicsBodyComponent::CollectAssetReferences` override to preserve its `PhysicsShapeSource` conditional filtering.

## Migration Plan

1. **Phase 1 — Core & Framework Primitives**: Add `FixedString`, `AssetRef`, `AssetRefInfo` on `TypeInfoRT` / `TypeInfoObj`, `Asset.h` `AssetTraits` concept bridge, and typed `AssetManager` / `AsyncAssetSlot` overloads; add Core and Framework unit tests (including cross-DLL `RegisteredId` parity and compile-time mismatch assertions).
2. **Phase 2 — Classifier, Visitor, Codecs, Editor & MCP**: Add `ReflectionVisitor` + `ClassifyReflectedType`, rewrite `CollectReflectedAssetReferences` on top of it (retaining temporary `CommonPropertyKey::ASSET_TYPE` fallback only until Phase 3 finishes), integrate `AssetRefInfo` into `BinaryArchive`, `JsonArchive`, `WorldAsset`, `SceneReflection`, `PropertyDescriptor`, `PropertyEditorRegistry`, `AssetReflectedWidget`, and `McpSchemaBuilder`; add full unit test coverage across all four container families (`vector`, `array`, `optional`, `map`/`set`).
3. **Phase 3 — Persisted Schema Migration**: Migrate all persisted component, subsystem config, and asset structs across `Audio`, `Particle`, `Animation` (plus separate non-asset graph IDs in `GraphProperties.cpp`), `Aurora`, `Weather`, `Jolt`, `Recast`, `SoftBody`, `Terrain`, and `Vegetation`; remove redundant hand-written `CollectAssetReferences` overrides (`SoftBodyComponent`, `RecastModule`) while keeping `PhysicsBodyComponent`'s conditional override.
4. **Phase 4 — Legacy Cleanup & Full Verification**: Remove the legacy raw-`Uuid` `CommonPropertyKey::ASSET_TYPE` crawling fallback from `CollectReflectedAssetReferences` (and audit remaining `CommonPropertyKey::ASSET_TYPE` occurrences so none remain on persisted asset fields), run headless CPU unit test suites across Core, Framework, Content, Audio, Particle, Animation, Aurora, Sandbox, MCP, and plugins, and verify zero compiler warnings/errors.

## Open Questions

- Should `CommonPropertyKey::ASSET_TYPE` be completely removed from `PropertyCommon.h` in Phase 4 once `GraphProperties` migrates to `EDITOR_HINT`, or kept deprecated only for any external/custom widget tests? **Default decision**: Audit all remaining references in Phase 4; if zero production call sites remain after migrating `GraphProperties` and tests, remove `CommonPropertyKey::ASSET_TYPE` and `TypeMemberBuilder::AssetType()` cleanly in Phase 4 (or keep only if a verified non-asset editor consumer still requires it).
