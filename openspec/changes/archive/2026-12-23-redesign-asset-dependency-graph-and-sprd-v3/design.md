## Context

Stage 1 (`refactor-asset-vfs-identity-and-metadata-roles`) hardened Core VFS/positional I/O, canonicalized source identity, isolated lockfiles in `.sky/locks/`, separated pure `*.Metadata` modules across all engine subsystems/plugins, and introduced the single declarative registry `configs/modules.json`.

Stage 2 (`redesign-asset-dependency-graph-and-sprd-v3`) addresses the next structural tier of the V3 Asset Architecture without backwards-compatibility constraints:
1. **Conflated Dependency Graph**: `AssetDataBase::BuildDependencyGraph` uses post-cook `AssetSourceInfo::dependencies`, which is empty on clean checkouts and mixes runtime load references with build inputs (creating a `World <-> NaviMesh` cycle, polluting `ParticleEffect` runtime dependencies with baked `.curve` sources, and failing to order `.skeleton` ahead of `.anim`).
2. **Handwritten Reference Collectors**: `ComponentFactory::PersistentReferenceCollector` and `WorldSubSystemRegistration::collectAssetReferences` resulted in 7 components with reflected `AssetRef` fields passing `nullptr` (silently dropped by `SceneWorldCompiler`), 4 components hiding validation inside collectors, and `WorldAsset` rejecting/omitting subsystem asset references.
3. **Header-Heavy `SPRD v2` & Narrow `SPDI v1`**: `SPRD v2` allows 256 MiB uncompressed headers by default; `AudioClip`, `Terrain`, `NaviMesh`, and `Vegetation` stuff all binary payloads into headers while leaving Bulk empty; `PVS` bypasses `AssetManager` entirely via `AssetDataBase::GetWorkSpaceFs()`; and `product.idx` (`SPDI v1`) stores only `path -> Uuid`, forcing linear `.bin` opens during audit/graph queries and duplicating binary serialization in `python/package_project.py`.
4. **Live-World Coupling in `NaviMeshBuilder`**: `NaviMeshBuilder` still aborts when `NavigationSystem` runtime isn't registered, spawns a live `World` with 64-round `WaitForLoads()` polling, skips `decoded.cells`, registers in `Init()` instead of `RegisterMeta()`, and links `RecastNavigation.Runtime.Static`.

## Goals / Non-Goals

**Goals:**
- Establish strictly orthogonal **Build Graph** (`AssetBuilder::GatherBuildInputs` -> `BuildInputManifest`) and **Runtime Reference Graph** (`CollectReflectedAssetReferences` + `SPRD v3` / `SCAT v1`).
- Eliminate 100% of handwritten `PersistentReferenceCollector` and `WorldSubSystemRegistration::collectAssetReferences` callbacks; add `SoftAssetRef<T>` / `TaggedSoftAssetRef<Name>`.
- Upgrade products to **`SPRD v3`** (16 MiB `MAX_HEADER_BYTES`, default LZ4 header compression when `plain > 256 B` and smaller, per-dependency `depFlags`, bulk slice validation, zero v1/v2 decoding).
- Replace **`product.idx` (`SPDI v1`)** with **`catalog.bin` (`SCAT v1`)** exposing O(log N) path and UUID lookup, interned types, sizes, checksums, and flat runtime dependency pools without opening `.bin` files; delegate staging catalog pruning from Python to `AssetTool --prune-catalog`.
- Enforce mandatory Header/Bulk splits across **`AudioClip` (`AUDC v1`)**, **`Terrain` (v2)**, **`NaviMesh` (v3)**, **`Vegetation` (v2 + new `SkyVegetation.Builder`)**, and **`PVS` (`SPVS v1` + `PVS.Metadata` + `PVS.Builder`, deleting workspace-FS access)**.
- Make **`NaviMeshBuilder`** 100% headless and data-driven (`RegisterMeta()`, zero live `World` / `WaitForLoads()`, synchronous `InspectProduct` physics + terrain cook collectors across actors and streaming cells).

**Non-Goals:**
- Content-addressed `cache/ddc/v1/`, unified `configs/cook_targets.jsonc`, and `SourceSnapshot` single-read CookEngine (deferred to Stage 3).
- Handle-free `BulkIoService`, non-blocking `LoadAssetClosureAsync` state machine, and per-UUID `AsyncAssetSlot` hot-reload (deferred to Stage 4).
- C++ `AssetTool pack` / `PackageWriter` / `shader-usage.json` emitter and full `package_project.py` retirement (deferred to Stage 5).
- Adding new cooked asset pipelines for `engine/ui` or `engine/script` (neither currently has runtime asset loaders).

## Decisions

### 1. Orthogonal Dual-Graph Contract (`BuildInputManifest` + `GatherBuildInputs`)
- **Decision**: Remove `AssetBuilder::CollectAdditionalInputFiles` (which returned OS-specific absolute paths) and add:
  ```cpp
  struct SourceReadView {
      FileSystemPtr filesystem;
      FilePath      logicalPath;
      std::string   mount;
      Uuid          uuid;
      AssetDataBase *database = nullptr;
  };

  struct BuildInputManifest {
      std::vector<FilePath> auxiliaryFiles;    // mount-local auxiliary source files (e.g. .layer.world, .prefab.world, .payload.world)
      std::vector<Uuid>     upstreamProducts;  // UUIDs whose cooked products must finish in an earlier wave
      std::vector<Uuid>     upstreamSources;   // registered source UUIDs read as raw files at cook time
  };

  virtual ProductStatus GatherBuildInputs(const SourceReadView &view, BuildInputManifest &out) const;
  ```
  Split `AssetBuilder::AddAssetDependency` into `AddRuntimeDependency(asset, id, isSoft = false)` (writes strictly to `asset->AddDependencies`) so builders never accidentally inject runtime-only edges (such as `World -> NaviMesh`) into the Build DAG.
- **Builder Mappings**:
  - `WorldBuilder`: `auxiliaryFiles` = transitive `.layer.world`/`.prefab.world`/`.payload.world`; runtime deps = all `WorldAssetData::roots` (including `NavigationSubSystemConfig::navMeshAsset`).
  - `NaviMeshBuilder`: `auxiliaryFiles` = `.world` + sublayers/prefabs/payloads (or `upstreamProducts` = cooked `World` for non-`.world` scenes); `upstreamProducts` += every `PhysicsCollision` and `Terrain` UUID discovered via `NaviCookGeometryRegistry::CollectCookInputs`; runtime deps = empty (never references `World`).
  - `ParticleEffectBuilder`: `upstreamSources` = all referenced `.curve` UUIDs (baked into LUTs); runtime deps = renderer `texture` and `mesh` UUIDs only (zero `.curve` runtime deps).
  - `ClipBuilder`: `upstreamProducts` = `skeletonUuid` (when non-null); **fail-closed** in `Request()` when `skeletonUuid` is non-null and cannot be resolved (never silently skipping `Validate` or ACL compression).
  - `GraphBuilder`: `upstreamProducts` = owner source UUIDs for any referenced generated `AuroraSkeleton`/`AnimationClip` children so generated catalog entries exist prior to graph validation.
  - `AuroraSkinRigBuilder`: `upstreamSources` = `recipe.sourceMesh`, `upstreamProducts` = external `recipe.skeleton`; also overrides `ConfigurationFiles()` with `mesh_build_presets.json`.
  - `SoftBodyBuilder`: `upstreamSources` = `recipe.source`; also overrides `ConfigurationFiles()` with `mesh_build_presets.json`.
- **Cold Wave Planning**: `AssetTool` runs `GatherBuildInputs` across all selected sources before `TopologicalWaves`, resolving `upstreamProducts` and `upstreamSources` to owning source UUIDs via `AssetDataBase::GetOwner` to populate both Build DAG wave edges and `CookKeyInput::directDepCookKeys` / `extraInputFiles`.
- **Alternative Considered**: Persisting `dependencies` in `assets.jsonl`. Rejected because committed manifests should never store derived build caches, and persisted single-graph edges still conflate build inputs with runtime references.

### 2. Universal Reflection Reference Extraction & `SoftAssetRef<T>`
- **Decision**:
  - Add `SoftAssetRef<T>` and `TaggedSoftAssetRef<Name>` in `AssetRef.h` sharing `AssetRefBase` layout (16-byte trivially copyable `Uuid`) with `AssetRefInfo::isSoft = true` and a distinct v5 namespace `SOFT_ASSET_REF_TYPE_NAMESPACE`. `AssetProductReference` gains `bool isSoft = false`. `ReflectionVisitor::CollectReflectedAssetReferences` automatically traverses both strong and soft `AssetRef`s across structs and all 4 container families.
  - Delete `ComponentFactory::PersistentReferenceCollector`, `ComponentFactory::CollectReflectedPersistentReferences`, `WorldSubSystemRegistration::collectAssetReferences`, and `MakeReflectedWorldSubSystemAssetCollector`.
  - `ComponentFactory::RegisterPersistentDataType<Data>(name, validateFn)` and `WorldSubSystemRegistry::RegisterPersistentSchema` retain validation callbacks (`validateData` / `validate`) exclusively for data validation; move validation previously buried in `SimpleRotateComponent`, `CameraComponent`, `DirectLightComponent`, `WeatherVolumeComponent`, and `PhysicsBodyComponent` collectors into their `validateData` callbacks.
  - Change `phy::ShapeDesc::mesh` (`engine/physics/include/physics/PhysicsShapes.h`, where `Physics` already links `Framework`) from raw `Uuid` to `TaggedAssetRef<"AuroraMesh">`. Normalize `PhysicsBodyData` so inactive shape fields do not carry stale asset UUIDs (`ValidatePhysicsBodyData` / setters clear inactive branch refs), removing the last special-case collector.
  - Remove unused raw `Uuid source` fields from `TerrainComponentData` and `VegetationComponentData`.
  - Register `"Terrain"` (in `Terrain.Metadata` / `TerrainRender`) and `"Vegetation"` (in `Vegetation.Metadata` / `VegetationRender`) in `WorldSubSystemRegistry`.
  - Update `SceneWorldCompiler` and `WorldAsset` (`ValidateTransient`, `ValidateWorldConfig`, `CaptureWorldAssetSelected`) to extract component and world subsystem references uniformly via `CollectReflectedAssetReferences` (fixing the 7 dropped components and omitted `NavigationSubSystemConfig::navMeshAsset` roots).
- **Alternative Considered**: Keeping an optional custom collector override for `PhysicsBodyComponent`. Rejected because keeping any manual collector seam invites future drift; typing `ShapeDesc::mesh` and normalizing inactive branches eliminates all manual collectors cleanly.

### 3. `SPRD v3` Product Envelope (Zero v1/v2 Compatibility)
- **Decision**:
  - `ASSET_PRODUCT_VERSION = 3`; reject any version `!= 3` with `ProductError::Unsupported`.
  - Tighten `ProductCodec::MAX_HEADER_BYTES = 16ULL * 1024ULL * 1024ULL` (16 MiB) and remove duplicate hardcoded caps in `AssetManager.cpp`.
  - Default `AssetManager::compressProducts = true` with `CompressionMethod::LZ4` when `SKY_FRAMEWORK_BUILTIN_LZ4` is enabled. `ProductCodec::EncodePayload` compresses the plain header only when `plainHeader.size() > 256` and compressed output is strictly smaller than `plainHeader.size()`, setting `ASSET_PRODUCT_FLAG_HEADER_COMPRESSED` and `codecId = CompressionMethod::LZ4`; otherwise stores uncompressed (`flags = 0`, `codecId = 0`).
  - Plain header payload layout:
    `u32 typeLen + typeBytes + u32 depCount + depCount * (16B Uuid + u8 depFlags) + u32 typedPayloadSize + typedPayloadBytes`
    where `depFlags` bit 0 (`ASSET_DEP_FLAG_SOFT = 1u << 0`) marks soft references and reserved bits are rejected.
  - Extend `AssetProductData` with `std::vector<uint8_t> bulk;` so `SaveProductData` supports bulk payloads.
  - Add `virtual bool ValidateProductBulk(const AssetBase &asset, uint64_t bulkSize) const` on `AssetHandlerBase` (invoked during `EncodeProduct` and `LoadAsset`/`VerifyFullProduct`) so handlers with Bulk offset tables enforce exact slice bounds against `header.bulkSize`.

### 4. Unified Binary Catalog `catalog.bin` (`SCAT v1`) Replacing `product.idx` (`SPDI v1`)
- **Decision**: Delete `ProductIndex` (`SPDI v1` / `product.idx`) and introduce `AssetCatalog` (`catalog.bin`, magic `0x54414353` `"SCAT"`, version `1`) in `engine/framework/{include,src}/framework/asset/AssetCatalog.{h,cpp}`:
  - **64-byte Little-Endian Header**: `magic(4)`, `version=1(4)`, `flags=0(4)`, `assetCount(4)`, `pathCount(4)`, `depCount(4)`, `typeCount(4)`, `reserved=0(4)`, `stringTableSize(8)`, `bodySize(8)`, `bodyChecksum(8, FNV-1a64)`, `reserved64=0(8)`.
  - **Body Tables** (exact size = `bodySize`, validated before any allocation):
    1. `TypeTable`: `typeCount * 8B` (`u32 nameOffset`, `u32 nameLength` into `StringTable`).
    2. `AssetEntryTable`: `assetCount * 72B`, strictly sorted by `Uuid`: `{Uuid(16), typeIndex(4), chunkId(4), flags(4), depOffset(4), depCount(4), pathOffset(4), pathLength(4), reserved(4), headerSize(8), bulkSize(8), contentChecksum(8)}`.
    3. `PathTable`: `pathCount * 24B`, strictly sorted by `(pathHash, canonicalPath)`: `{pathHash(8), pathOffset(4), pathLength(4), assetIndex(4), reserved(4)}`.
    4. `DependencyPool`: `depCount * 20B` (`Uuid(16)`, `u32 flags(4)`).
    5. `StringTable`: `stringTableSize` bytes of UTF-8 type names and canonical logical paths.
  - `AssetCatalogCache` caches immutable snapshots per bundle filesystem; `AssetManager::PublishProducts`, `RemoveProductsFromWritableBundles`, `RemoveProductPathFromWritableBundles`, and `CookCache::ReclaimOrphanProducts` update `catalog.bin` atomically under `product.lock`.
  - `AssetManager` exposes `FindCatalogEntry(uuid)` and `GetCatalogDependencies(uuid)` (zero `.bin` opens), and `AssetManager::BuildDependencyGraph(graph)` populates the complete runtime graph directly from mounted `catalog.bin` files.
  - `AssetTool` replaces `--dump-index <product.idx>` with `--dump-catalog <catalog.bin>` and adds `--prune-catalog <catalog.bin> --closure <asset-closure.json>`. `python/package_project.py` deletes its duplicate Python binary `SPDI` serializer (`SPDI_HEADER`/`prune_product_idx`) and invokes `AssetTool --prune-catalog` during staging (until Stage 5 moves packaging fully into C++).
  - Remove legacy Stage 1 aliases `HashedAssetBundle` / `PackageAssetBundle` or keep cleanup tight (replacing `HashedAssetBundle` in touched tests with `AssetProductBundle`).

### 5. Mandatory Domain Bulk Splits, `SkyVegetation.Builder`, `PVS` Integration & Headless `NaviMeshBuilder`
- **`AudioClip` (`AUDC v1`)**: Header stores `magic=0x43445541`, `version=1`, `AudioClipDesc` (excluding raw bytes), `encodedOffset`, `encodedSize`. `AudioBuilder` writes encoded bytes to Bulk via `asset->AddBulk(...)`. `CreateAudioClipFromAsset(const Asset<AudioClip> &asset)` reads encoded bytes via `asset.ReadBulk(encodedOffset, encodedSize)`. `ValidateProductBulk` enforces `encodedOffset + encodedSize <= bulkSize`.
- **`Terrain` (v2)**: Header stores `version=2`, `TerrainMeta`, `TerrainTileManifest` (including `hasData`), and per-tile per-LOD bulk slice tables (`heightSlice{offset, size}`, `splatSlices[]`). `TerrainBuilder` packs all LOD heightmaps/splatmaps into Bulk. `TerrainSystem::Setup` retains `TerrainAssetPtr`, and `TerrainTileLoadTask` loads ONLY the requested `(coord, lod)` slices via `asset->ReadBulk(...)` instead of copying inline RAM vectors.
- **`NaviMesh` (v3) & Headless `NaviMeshBuilder`**:
  - Retire `NaviMeshData` v1/v2; v3 header stores `mode`, `params` (version 3), `offMeshLinks`, `tileTable` (`tx, ty, layer, bulkOffset, bulkSize`), and `fullDataSlice{bulkOffset, bulkSize}`. Detour tile/full blobs reside strictly in Bulk; `CreateNaviMeshFromAsset` and `NavigationSystem` streaming read tiles via `asset->ReadBulk(...)`.
  - Delete `NaviMeshBuilder`'s `NavigationSystem` runtime check, `InstantiateNavigationBuildWorld`, `SanitizeNavigationConfig`, and 64-round `WaitForLoads()` loop. Always run headless data-driven compilation over `DecodeWorldData` traversing BOTH `decoded.actors` AND `decoded.cells[*].actors`.
  - Extend `ai::NaviCookGeometryRegistry` with `const AABB &bounds`, `const ProductBundleKey &bundle`, and `CollectCookInputs(componentTypeId, persistentData, outUpstreamProducts)`. Update `JoltPhysics.Builder` to read `CollisionAsset` synchronously via `InspectProduct` (zero `LoadAsset`/`BlockUntilLoaded()`), and register a `TerrainComponent` collector in `SkyTerrain.Builder` (adding `SkyTerrain.Builder` to `SkyNavigation.Builder`'s `optionalDependencies` in `configs/modules.json`).
  - Register `NaviMeshBuilder` in `NaviMeshBuilderModule::RegisterMeta()` and remove `RecastNavigation.Runtime.Static` from `NavigationBuilder.Static`.
- **`Vegetation` (v2 + `SkyVegetation.Builder`)**:
  - Upgrade `VegetationAssetData` to `version = 2`: header stores `config` (including `exclusion` boxes/corridors), `palette` (16-byte raw `Uuid` for `species.mesh`), `densityMapDescriptors` (`origin, resolution, sizeX, sizeY, bulkOffset, bulkSize`), `instanceCount`, `instancesBulkOffset`, `instancesBulkSize`. Density map payloads and flat `VegetationInstance[]` buffers live in Bulk.
  - Expand `VegetationSourceData` JSON codec (`.vegetation`) to represent full `config`, `exclusion`, `palette`, density maps, and authored instances; add `plugins/vegetation/builder/` (`VegetationBuilder.Static` / `SkyVegetation.Builder`, `SKY_DEVELOP`-gated) registering `species.mesh` UUIDs via `AddRuntimeDependency` and packing Bulk buffers. Update `VegetationComponent` to read instances via `ReadBulk`.
- **`PVS` (`SPVS v1` + `PVS.Metadata` + `PVS.Builder`)**:
  - Remove `if (SKY_MOBILE) return()` in `plugins/pvs/CMakeLists.txt` (`PVS.Core` is pure platform-independent math/bitsets).
  - Add bounds-checked `PVSSector::Load` (validating `version == 1`, `chunkSize`, `cells.size()`, `chunks.size()`, remaining stream bytes before allocation, zero caller clobber on failure).
  - Add `plugins/pvs/metadata/` (`PVS.Assets.Static` / `PVS.Metadata`) defining `PVSAsset` (`ASSET_TYPE = "PVS"`, `magic = 0x53565053` `"SPVS"`, `version = 1`): header stores `PVSConfig`, `cellDataSize`, and sorted `PVSSectorBulkEntry{coord, bulkOffset, bulkSize}`; Bulk stores serialized `PVSSector` payloads.
  - Replace `PVSSectorProvider`/`PVSSectorWriter` workspace-FS direct reads (`AssetDataBase::GetWorkSpaceFs()`) with `AssetPVSSectorProvider` backed by `Asset<PVSAsset>` + `ReadBulk(...)` (keeping abstract `IPVSSectorProvider`/`IPVSSectorWriter` for unit tests and tools).
  - Add `plugins/pvs/builder/` (`PVS.Builder.Static` / `PVS.Builder`, `.pvs` JSON/binary source -> `PVSAsset`, `SKY_DEVELOP`-gated), `plugins/pvs/plugin.json`, and register `PVS.Metadata`, `PVS.Builder`, and `SkyVegetation.Builder` in `configs/modules.json`.

## Risks / Trade-offs

- **All pre-existing cooked binaries invalidated** -> Expected and explicitly approved (`不要做兼容和迁移处理，可以淘汰旧资产`); clean error messages report unsupported `SPRD` / `SCAT` / codec version so stale local caches fail loudly instead of misinterpreting bytes.
- **Broad test suite churn across `FrameworkTest`, domain tests, and Python packaging tests** -> Update all C++ test fixtures (`AssetProductTest`, `AssetIndexFileTest`/`AssetCatalogTest`, `WorldAssetTest`, `ClipBuilderTest`, `ParticleEffectBuilderTest`, `AudioBuilderTest`, `TerrainPluginTest`, `VegetationPluginTest`, `NavigationBuilderTest`, `PVSTest`) and `python/tests/asset_product_test_helpers.py` cleanly in the same change.
- **`AssetTool --prune-catalog` invoked by `python/package_project.py`** -> Requires passing/resolving the `AssetTool` binary path (which `package_project.py` already resolves for `--audit-products` immediately beforehand in `stage_bundles`), keeping staging self-contained until Stage 5 replaces Python staging entirely.
- **Terrain + Physics bulk reads inside `NaviMeshBuilder` offline cook** -> `InspectProduct` reads header + verifies bulk; add a lightweight helper `InspectProductAndBulk` or open the bundle file to read specific Bulk slices for `TerrainAsset` / `CollisionAsset` synchronously without touching the async `AssetExecutor` load pool.
