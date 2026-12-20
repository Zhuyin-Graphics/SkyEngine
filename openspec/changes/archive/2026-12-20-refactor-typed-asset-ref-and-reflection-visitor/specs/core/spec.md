## ADDED Requirements

### Requirement: Typed POD asset reference and compile-time asset tags

`engine/core` SHALL provide generic `FixedString<N>` (C++20 structural compile-time string, `N > 0`), `Uuid::IsCanonicalString` / `Uuid::TryParseCanonical`, and a domain-agnostic RTTI extension hook (`TypeExtension` on `TypeInfoRT` and `TypeExtensionTraits<T>` consumed by `TypeInfoObj<T>`). `engine/framework/include/framework/asset/AssetRef.h` SHALL provide a 16-byte standard-layout, trivially copyable `AssetRefBase` (wrapping a single `Uuid id`), `AssetTag<FixedString>` (a lightweight compile-time tag carrying `ASSET_TYPE`), unified `AssetTraits<T>`, `template <typename T> struct AssetRef : AssetRefBase`, and `template <FixedString Name> using TaggedAssetRef = AssetRef<AssetTag<Name>>`. `AssetRef<T>` SHALL satisfy `sizeof(AssetRef<T>) == sizeof(Uuid)` and `std::is_standard_layout_v<AssetRef<T>>`, SHALL prevent implicit assignment or comparison between `AssetRef<T>` and `AssetRef<U>` with distinct target asset types, and SHALL permit zero-cost conversion between `AssetRef<T>` and `AssetRef<U>` when `AssetTraits<T>::ASSET_TYPE == AssetTraits<U>::ASSET_TYPE` (such as between a decoupled `TaggedAssetRef<"AuroraSkeleton">` and a concrete `AssetRef<aurora::Skeleton>`). `AssetRef<T>` SHALL define `BinarySerializable = void` and SHALL NOT depend on `Aurora` or any plugin module.

#### Scenario: Compile-time type safety rejects mismatched asset references
- **WHEN** code attempts to assign or construct an `AssetRef<AudioClip>` from an `AssetRef<Mesh>` or from an unrelated `TaggedAssetRef<"AuroraTexture">`
- **THEN** compilation SHALL fail without silent `Uuid` coercion

#### Scenario: Decoupled tag and concrete asset type interoperate cleanly
- **WHEN** a decoupled module holds `TaggedAssetRef<"AuroraSkeleton">` and an adaptor module holds `AssetRef<aurora::Skeleton>` where both resolve to `ASSET_TYPE == "AuroraSkeleton"`
- **THEN** conversion between the two types SHALL succeed with zero runtime overhead and preserve the exact underlying `Uuid`

#### Scenario: Standard-layout POD storage invariant
- **WHEN** `AssetRef<T>` is inspected at compile time
- **THEN** `sizeof(AssetRef<T>) == sizeof(Uuid)`, `std::is_trivially_copyable_v<AssetRef<T>>` is true, and `std::is_standard_layout_v<AssetRef<T>>` is true

### Requirement: Type-erased AssetRef runtime metadata via Core TypeExtension hook

`engine/core` SHALL expose generic `TypeExtension { Uuid kind; const void *data; }` on `TypeInfoRT` and `TypeExtensionTraits<T>` in `TypeInfoObj<T>` without coupling `Core` to asset semantics. `engine/framework/include/framework/asset/AssetRef.h` SHALL define `AssetRefInfo` (`std::string_view assetType`, `const Uuid &(*readUuid)(const void *)`, `void (*writeUuid)(void *, const Uuid &)`), `GetAssetRefInfo(const TypeInfoRT *)`, and `TypeExtensionTraits<AssetRef<T>>`, automatically populating `ASSET_REF_EXTENSION_KIND` from `AssetTraits<T>::ASSET_TYPE` and deriving a deterministic cross-DLL `registeredId` via `Uuid::CreateNameV5(ASSET_REF_TYPE_NAMESPACE, assetType)` without requiring callers to register `AssetRef<T>` in `SerializationContext`.

#### Scenario: Automatic runtime metadata without manual reflection registration
- **WHEN** `TypeInfo<AssetRef<T>>::RtInfo()` is queried for any `AssetRef<T>` or `TaggedAssetRef<"...">` that was never explicitly passed to `SerializationContext::Register`
- **THEN** `GetAssetRefInfo(RtInfo())` SHALL be non-null with `assetType == AssetTraits<T>::ASSET_TYPE`, `readUuid` and `writeUuid` SHALL safely access the underlying `Uuid`, and `RtInfo()->registeredId` SHALL be non-empty and deterministic

#### Scenario: Cross-DLL identity consistency between tag and concrete type
- **WHEN** module A queries `TypeInfo<TaggedAssetRef<"AuroraTexture">>::RegisteredId()` and module B queries `TypeInfo<AssetRef<aurora::Texture>>::RegisteredId()`
- **THEN** both modules SHALL observe the exact same deterministic `registeredId` and identical `GetAssetRefInfo(info)->assetType`

### Requirement: Canonical reflected type classification and unified value visitor

`engine/framework` SHALL provide a canonical `ClassifyReflectedType(const TypeInfoRT *)` classifier (distinguishing `AssetRef`, `Uuid`, `Scalar`, `String`, `Name`, `Math`, `Enum`, `Any`, `Sequence`, `FixedArray`, `Optional`, `Associative`, `Struct`, and `Unsupported`), shared container key/value `TypeInfoRT` resolvers (`ResolveContainerValueTypeInfo`, `ResolveContainerKeyTypeInfo`), and a unified const and mutable `ReflectionVisitor` (`VisitReflectedValue` / `VisitReflectedObject`) with a strict recursion depth guard. `VisitReflectedValue` SHALL traverse `AssetRef` leaves, enums, scalar/value leaves, nested reflected structs, and all four composite container families (`sequenceView`, `fixedArrayView`, `optionalView`, `associativeView`), and SHALL power canonical `CollectReflectedAssetReferences` and mutable `RemapReflectedAssetReferences` utilities without duplicating container-crawling logic.

#### Scenario: Asset references discovered across all container kinds and nested structs
- **WHEN** `CollectReflectedAssetReferences` visits a reflected struct containing `AssetRef<T>` directly, inside nested structs, inside `std::vector<AssetRef<T>>`, `std::array<AssetRef<T>, N>`, `std::optional<AssetRef<T>>`, and `std::map<std::string, AssetRef<T>>` / `std::unordered_map` / `std::set`
- **THEN** every valid non-nil `AssetRef<T>` SHALL be reported with its exact `Uuid` and `GetAssetRefInfo(info)->assetType`, while nil references and non-asset `Uuid` fields (such as actor IDs) SHALL be ignored

#### Scenario: Mutable visitor remaps asset references in place
- **WHEN** `RemapReflectedAssetReferences` runs with a mapping function over a reflected struct containing `AssetRef<T>` inside direct members, nested structs, sequences, optionals, and associative map values (leaving set/map keys immutable)
- **THEN** every matching `AssetRef<T>` value SHALL be updated in place and member `setterFn` / `valueChangedFn` hooks SHALL be honored when fields lack direct address access

#### Scenario: Depth guard stops pathological recursion safely
- **WHEN** `VisitReflectedValue` traverses a graph whose nesting exceeds `MAX_REFLECTION_DEPTH`
- **THEN** traversal SHALL stop and return an explicit failure status without overflowing the call stack

### Requirement: First-class AssetRef serialization in JSON and Binary archives

`BinaryArchive` and `JsonArchive` SHALL recognize `TypeInfoRT::assetRefInfo` directly through the canonical type classifier and `AssetRefInfo::readUuid` / `writeUuid` hooks. `BinaryArchive` SHALL serialize `AssetRef<T>` as 16 raw UUID bytes (wire-compatible with raw `Uuid`), `JsonArchive` SHALL serialize `AssetRef<T>` as a canonical UUID string (wire-compatible with raw `Uuid`), and both archives SHALL resolve container element/value types directly from `ContainerInfo::valueTypeInfo` so containers such as `std::vector<AssetRef<T>>`, `std::optional<AssetRef<T>>`, `std::array<AssetRef<T>, N>`, and `std::map<std::string, AssetRef<T>>` round-trip without requiring explicit `SerializationContext::Register` calls for `AssetRef<T>`.

#### Scenario: Binary and JSON round-trip of AssetRef fields and containers
- **WHEN** a reflected struct containing direct `AssetRef<T>`, `std::vector<AssetRef<T>>`, `std::optional<AssetRef<T>>`, and `std::map<std::string, AssetRef<T>>` is saved and loaded through `BinaryArchive` and `JsonArchive`
- **THEN** all `AssetRef<T>` UUIDs SHALL round-trip identically and binary/JSON wire encodings SHALL match the equivalent `Uuid` wire layout

#### Scenario: Invalid AssetRef JSON input does not corrupt destination
- **WHEN** `JsonInputArchive` encounters a non-string or malformed UUID value for an `AssetRef<T>` member
- **THEN** deserialization SHALL report an archive error and SHALL NOT overwrite the destination `AssetRef<T>` with corrupt bytes
