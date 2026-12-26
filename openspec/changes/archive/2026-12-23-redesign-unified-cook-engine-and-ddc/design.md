# Design: Unified Cook Engine, Reflected Target Configuration, and Content-Addressed Asset DDC (Stage 3)

## Context

This change implements Stage 3 of the SkyEngine V3 asset architecture redesign on top of archived Stage 1 (`2026-12-23-refactor-asset-vfs-identity-and-metadata-roles`) and Stage 2 (`2026-12-23-redesign-asset-dependency-graph-and-sprd-v3`). Compatibility with legacy `asset_build_presets.json`, `image_build_presets.json`, `mesh_build_presets.json`, `asset_cook.jsonc`, `.cookstate`, and `products/common` + `products/tex_*` overlays is intentionally retired rather than bridged.

Future stages (runtime handle-free `BulkIoService`/non-blocking closure state machine and C++ `AssetTool pack`/platform parity) build directly on the `Intermediate/cooked/<target>/` + `cache/ddc/v1/` + `CookEngine` seams established here without needing to revisit cook configuration or editor cook orchestration.

## Goals / Non-Goals

- **Goals**:
  1. Single declarative `configs/cook_targets.jsonc` (engine baseline + deep-merged project overlay) with strict reflection-validated domain settings (`image`, `mesh`, `audio`, plus validated `shader` target metadata).
  2. One reflection-driven `CookSettingsCodec` powering config load validation, `extends` inheritance merge, sparse per-asset `assets.jsonl` overrides, `ReflectedFormView` editing/diffing, and deterministic canonical `CookKey` byte hashing — failing closed on unknown keys or out-of-range values.
  3. Content-addressed local DDC (`<workspace>/cache/ddc/v1/`) with `SKY_COOK_V3` keys, multi-product + `GeneratedAssetManifest` caching, cross-target `<portable>` reuse, optional read-only shared mirrors, corrupt-entry self-healing, and bounded LRU GC aligned with `ShaderLocalCache`.
  4. Pure target materialization into `<workspace>/Intermediate/cooked/<target>/` (1 UUID = 1 `SPRD v3` product + 1 `SCAT v1` `catalog.bin`), eliminating `common`+`tex_*` shadowing and `.cookstate` orphan heuristics.
  5. Single-read `SourceSnapshot` eliminating redundant disk reads during cold/warm cooks and keeping file I/O outside `mutationMutex`/`configMutex`.
  6. Unified C++ `CookEngine` driving both `AssetTool` CLI and Editor `AssetCookService`, plus Editor `Start()` config reload, `Shutdown()` cook drain, full-rescan `Assets -> Refresh`, `CommandService` Undo/Redo for asset mutations, and pre-delete dependent checks.
- **Non-Goals**:
  - Replacing `AssetBase::bulkFile` with `BulkIoService`, refactoring `LoadAssetClosureAsync`, or changing runtime hot-reload locking (deferred to runtime bulk I/O redesign).
  - Replacing `python/package_project.py` packaging, emitting `shader-usage.json` in C++, or replacing `products/bundles.json` in packaged distributions (deferred to C++ packager & platform parity stage; Stage 3 updates `package_project.py` minimally so staging consumes `Intermediate/cooked/<target>/` as a single non-overlapping bundle).

## Decisions

### 1. Target-Centric `configs/cook_targets.jsonc` & Deep-Merge Overlay
- **Schema**:
  - Top-level object MUST contain `"targets"` (object) and no unknown top-level keys.
  - Each target entry supports:
    - `"extends"`: optional string referencing another declared target (acyclic, validated transitively).
    - `"abstract"`: optional bool (default `false`); abstract bases (`base`, `pc_base`, `mobile_base`) participate in inheritance only and cannot be cooked directly.
    - `"shader"`: optional object with strictly `"targets"` (nonempty string array) and optional `"spirv"` (nonempty string).
    - Domain blocks (`"image"`, `"mesh"`, `"audio"`, or any domain key matching a registered `AssetBuilder::GetSettingsDomain()`): JSON objects merged field-by-field across `extends` root->leaf and project overlay.
- **Engine + Project Deep Merge**:
  - `CookConfig::LoadLayered(engineConfigsFs, projectConfigsFs, error)` reads engine `cook_targets.jsonc` first and deep-merges optional project `cook_targets.jsonc` on top (merging target fields and domain sub-objects rather than discarding engine targets). Parse failure is transactional and preserves previous state.
- **Resolution Semantics**:
  - `GetTargets(assetCookJson, requestedTarget)`:
    1. If `assetCookJson` specifies non-empty `cook.targets`, resolve each to its canonical concrete target name.
    2. Else if `requestedTarget` is non-empty, resolve canonical concrete target (case-insensitive) -> `{canonical}`.
    3. Else if `activeTarget` / `activePlatform` is set -> `{canonicalActive}`.
    4. Else return all concrete declared targets in sorted order.
  - `AssetBuilder::GetSettingsDomain()` returns the lowercase domain key (`"image"`, `"mesh"`, `"audio"`). Builders without settings return `{}`.

### 2. Reflection-Driven `CookSettingsCodec` & Builder Settings Contract
- Located in `engine/framework/{include,src}/framework/asset/CookSettingsCodec.{h,cpp}` using `SerializationContext` / `TypeNode` (no RTTI/`dynamic_cast`, no exceptions).
- **Capabilities**:
  - `ApplyJsonObject(type, jsonObj, instance, allowStringCoercion, error)`: validates every JSON member name against `type->members` (rejecting unknown keys explicitly!), validates scalar types, integer bounds, finite floats, 36-char UUIDs, `AssetRefBase` UUIDs, and reflected enums (exact case-sensitive enum names or range-checked integers rejecting `END`/out-of-range). `allowStringCoercion = true` is used for per-asset `assets.jsonl` `cook.settings[target]` where `ReflectedFormView` persists canonical string tokens, while `cook_targets.jsonc` uses strict typed JSON (`allowStringCoercion = false`).
  - `SerializeCanonicalBytes(type, instance, outBytes)`: iterates `type->members` sorted lexicographically by key and writes length-prefixed name + kind tag + normalized little-endian scalar/enum/UUID/string bytes for `CookKey` SHA-256 input.
  - `FormatSettingsMap(type, instance)` / `DiffSettings(type, baseline, edited)`: produce canonical reflected member names and canonical token strings (e.g., `"block"`, `"FAST"`, `"0"`), eliminating `"astcBlock"`/`"fast"`/`"unlimited"` drift.
- **`AssetBuilder` Base Methods**:
  - Builders with settings override only 4 lightweight hooks: `GetSettingsDomain()`, `GetSettingsType()`, `MakeDefaultSettings()`, and optional `ValidateSettings(const Any &, std::string &)`.
  - Base `AssetBuilder` implements `ResolveSettings`, `MakeSettings`, `DiffSettings`, and `DescribeSettings` once via `CookSettingsCodec` + `CookConfig`.
  - `AssetBuilderManager::ReloadCookConfig()` validates all concrete targets' domain blocks against every registered builder's `GetSettingsType()` + `ValidateSettings()` immediately on load, failing closed on any unknown key or invalid domain value.
- **Domain Migrations**:
  - **`AuroraImageBuilder`** (`"image"` -> `ImageCookSettings`): unifies `ImageBuildConfig` into `ImageCookSettings` (`encode`, `srgb`, `quality`, `block` in `{4,6,8}`, `maxSize`, `generateMip`), retires `ImageBuildPresets` and `image_build_presets.json`, removes silent bundle redirection, and reads `request.resolvedSettings` directly.
  - **`AuroraMeshBuilder` / `AuroraProceduralMeshBuilder` / `AuroraSkinRigBuilder` / `SoftBodyBuilder`** (`"mesh"` -> `MeshCookSettings`): retires `MeshBuildPresets`, `mesh_build_presets.json`, and `DefinitionMeshPresets()`. Registers `MeshCookSettings` (`defaultMaterial`, `tangents`, `optimize`, `skinning`, `mergeSubMeshesByMaterial`, `lodLevels`, `lodTargetRatio`, `lodTargetError`, `lodDistanceScale`, `materialBindings`) once in `Aurora.Cook` metadata phase. Wires resolved `MeshCookSettings` into `MeshOptimizer` across all mesh builders (fixing procedural/skinrig LOD omission) and into `MeshAuthoringCompiler` for `SoftBodyBuilder`. Updates `MeshStatistics.cpp` to read via `AssetManager::GetBundleFs(request.target)` and `request.resolvedSettings`.
  - **`AudioBuilder`** (`"audio"` -> `AudioCookSettings`): registers `AudioCookSettings` (`defaultLoadMode`, `defaultBus`, `loop`; reusing `AudioLoadMode` reflected by `Audio.Metadata`) in `SkyAudio.Builder::RegisterMeta()` and applies resolved settings to `AudioClipData::desc`.

### 3. Content-Addressed Local DDC (`cache/ddc/v1/`) & Pure Target Materialization
- **`AssetDdc`** (`engine/framework/{include,src}/framework/asset/AssetDdc.{h,cpp}`) replaces `CookCache.{h,cpp}` completely.
- **Layout**: `<ddcRoot>/v1/<cookKey[0:2]>/<cookKey>/`:
  - `<productUuid>.bin` (immutable `SPRD v3` bytes, written atomically before manifest commit)
  - `manifest.json` (written atomically last as commit barrier; schema v1 containing `cookKey`, `sourceUuid`, product descriptors + catalog metadata, and optional `generatedManifest` records/defaults so multi-product sources restore generated children cleanly on cache hit).
- **`SKY_COOK_V3` Key Formula**:
  - SHA-256 over length-prefixed fields: `"SKY_COOK_V3"`, `ASSET_PRODUCT_VERSION`, `productCompressionFlags`, `sourceUuid`, `builderId`, `builderVersion`, `isPlatformDependent ? canonicalTarget : "<portable>"`, `canonicalSettingsBytes`, `sourceSha256`, sorted `(logicalRelPath, sha256)` of auxiliary/upstream source inputs (zero absolute workspace paths), and sorted `(depUuid, depCookKey)` of upstream build dependencies.
- **Hit / Materialize / Self-Heal / GC**:
  - `TryLookup(cookKey, outEntry)`: checks local `<ddcRoot>/v1/` then configured `readOnlyMirrors`; verifies every referenced `<productUuid>.bin` passes fast `SPRD v3` 64-byte prefix + header checksum validation. Corrupt local entries are deleted automatically (`recoveries++`) and treated as misses; mirror hits are promoted atomically into local DDC.
  - `MaterializeProduct(...)`: skips write if destination already exists with identical `SPRD v3` prefix/header/bulk checksums; otherwise links via OS hard link into a temp sibling + atomic rename (falling back to atomic copy on cross-device or non-native FS).
  - `PruneIfNeeded()`: throttled mtime LRU touch (1h window) and bounded disk eviction to 80% of `maxDiskBytes` (default 2 GiB, 60s grace window), aligned with `ShaderLocalCache`.
- **Target Materialization (`Intermediate/cooked/<target>/`)**:
  - Full target cook (`CookAll`): materializes all active products, writes exact `SCAT v1` `catalog.bin` atomically, and deletes any leftover `<xx>/<uuid>.bin` not in the active set (exact-set reconciliation replacing `.cookstate` + `ReclaimOrphanProducts`).
  - Subset cook (Editor single-asset cook / `--cook-ids`): upserts cooked products and prunes deactivated generated children of cooked owners in `Intermediate/cooked/<target>/catalog.bin`, then refreshes `AssetManager` catalog cache and notifies listeners.

### 4. Single-Read `SourceSnapshot` & Unified `CookEngine`
- **`SourceSnapshot`** (`engine/framework/{include,src}/framework/asset/SourceSnapshot.{h,cpp}`):
  - Session-scoped `SnapshotFileCache` reads each primary source, auxiliary file, and upstream source file **once** from disk into an immutable `BinaryDataPtr` + computes SHA-256 once, outside `mutationMutex`/`configMutex`.
  - Passes an in-memory `BuildInputFile` inside `SourceReadView` to `GatherBuildInputs` (eliminating double reads during DAG discovery) and reuses the exact same `BinaryDataPtr` in `AssetBuildRequest::file` + `request.snapshot` on DDC misses.
  - Lightweight concurrency protection: captures `sourceRevision` and `configRevision` at snapshot time; publication checks revision equality (and lightweight stat/manifest check on writable mounts at final commit) instead of re-reading full source and config files 3–4 times per job.
- **`CookEngine`** (`engine/framework/{include,src}/framework/asset/CookEngine.{h,cpp}`):
  - Lives in `Framework` (already linked by both `AssetTool` and `EditorCore`, zero extra DLLs or layering inversions).
  - Executes 4 deterministic phases: (A) single-read `SourceSnapshot` capture + `GatherBuildInputs` -> `AssetDependencyGraph::TopologicalWaves` (fail-closed on cycle); (B) per-wave reflected settings resolution + `SKY_COOK_V3` `CookKey` + DDC lookup/materialization; (C) parallel `cookPool` builds on DDC miss + DDC store + wave barrier; (D) atomic `catalog.bin` commit + exact-set reconciliation + `PruneIfNeeded()`.
  - Exposes synchronous `Run(options)` (for `AssetTool` CLI and tests) and asynchronous `RunAsync(options, onDone)` (for Editor `AssetCookService`, posting `OnAssetBuildFinished` to `ThreadRole::Main`).
- **Dead Plumbing Removal**:
  - Delete `ICookRunner.h`, `AssetManager::SetCookRunner`, `EnsureAssetProductBundle` / `toolBundles`, `HashedAssetBundle` / `PackageAssetBundle` aliases, and write-only `AssetBuilderManager::SetInterMediateFs`. Migrate `AssetProductTest` and `AssetDependencySemanticsTest` to test concurrent `AllowCook` coalescing through a real test `AssetBuilder`.

### 5. Sandbox Editor Integration & Packaging Bridge
- **`AssetCookService`**: delegates `CookOne` / `CookAll` to `CookEngine::RunAsync` against the active target (`AssetBuilderManager::GetCookConfig().GetActivePlatform()`), keeping UI thread non-blocking and firing `EditorAssetCatalog::OnBuildFinished` with DDC-hit status.
- **`SandboxModule`**:
  - `BuildEditor` configures `AssetBuilderManager::SetWorkSpaceFs` (which initializes `AssetDdc` at `<project>/cache/ddc/v1/` and mounts `<project>/Intermediate/cooked/<activeTarget>/` as the active `AssetProductBundle`).
  - `Start()` calls `AssetBuilderManager::ReloadCookConfig()` after all builder modules are initialized, followed by `AssetDataBase::RebuildCacheFromScan()` and `EditorAssetCatalog::Refresh()`.
  - `Shutdown()` drains `AssetCookService` and `AssetExecutor::WaitForAll()` before releasing `projectLock` or tearing down renderer.
- **`Assets -> Refresh` (`asset.refresh`)**: invokes `EditorAssetCatalog::RefreshFromDisk()` running `AssetDataBase::RebuildCacheFromScan()`, `AssetBuilderManager::ReloadCookConfig()`, stale `cookStates` invalidation, dependency graph rebuild, and observer notification.
- **`EditorAssetCatalog` & `AssetViewerWidget`**: switch `GetTargetInfos`, `GetCookSettings`, `MakeCookSettingsEditCommand`, and `ApplyCookSettings` to use inherited target settings from `CookConfig` + `AssetBuilderManager` so `ReflectedFormView` displays accurate target baselines and resets cleanly for Image, Mesh, and Audio assets.
- **`AssetMutationService` Undo/Redo & Pre-Delete Warning**:
  - Add `FindDependents(uuid)` merging `EditorAssetCatalog::GetDependents(uuid)` and `AssetManager::BuildDependencyGraph` (capturing `SCAT v1` catalog runtime references even before opening scenes).
  - Add `AssetDataBase::RestoreAsset(mount, path, uuid, bytes, cookJson)` so `MakeMoveAssetCommand`, `MakeDuplicateAssetCommand`, and `MakeDeleteAssetCommand` (`UndoCommand`) execute reversibly through `CommandService`.
  - Wire `SandboxEditorActions` (`asset.delete`, `asset.duplicate`) and rename/move handler through `CommandService` and check `FindDependents(uuid)` before deleting (surfacing warning/confirmation via `ModalDialog` when dependents exist instead of silently breaking referencing worlds/assets).
- **Packaging Bridge (`python/package_project.py` & `GameApplication`)**:
  - `run_cook` invokes `AssetTool --project <p> --engine <e> --cook-all --target <target>` without renaming `<project>/products`, preserving `cache/ddc/v1/` and `Intermediate/cooked/<target>/` across runs.
  - `stage_bundles` copies `<project>/Intermediate/cooked/<target>/` into `<dest>/products/<target>/` (1 target bundle, zero `common`+`tex_*` overlap) and writes single-bundle `products/bundles.json` until the subsequent C++ packager stage retires `package_project.py` and `bundles.json`.
  - Dev `GameApplication` (`--project`) mounts `<project>/Intermediate/cooked/<hostPlatform>/`; packaged `GameApplication` continues mounting `products/bundles.json` (single target bundle).

## Risks / Trade-offs

- **Risk**: Large refactor touching `Framework`, `Aurora.Cook`, `Audio.Builder`, `SoftBody.Builder`, `AssetTool`, `SandboxEditor`, `GameApplication`, and `python/` packaging scripts in one stage.
  - **Mitigation**: Keep strict layered build order: (1) `CookConfig` + `CookSettingsCodec` + `configs/cook_targets.jsonc` -> (2) Domain builders (`Image`, `Mesh`, `SoftBody`, `Audio`) -> (3) `AssetDdc` + `SourceSnapshot` + `CookEngine` + dead-code cleanup -> (4) `AssetTool` + `GameApplication` + `python/package_project.py` -> (5) `SandboxEditor` integration -> (6) full CPU CTest + Python + E2E verification.
- **Risk**: Existing tests referencing deleted `asset_build_presets.json`, `image_build_presets.json`, `mesh_build_presets.json`, `CookCache`, `ICookRunner`, or `products/common`.
  - **Mitigation**: All callers were audited upfront; update every affected C++ and Python test cleanly to verify the V3 target-centric DDC behavior (including new tests for unknown-key rejection, cross-platform portable DDC hits, multi-product generated manifest DDC hits, single-read snapshot invariants, Editor `CookEngine` / `RefreshFromDisk` / mutation Undo/Redo / pre-delete dependent checks).
- **Risk**: Hard-linking DDC files into `Intermediate/cooked/<target>/` could fail across filesystems or on in-memory test VFS.
  - **Mitigation**: Detect native filesystem paths via `NativeFileSystem`; attempt `create_hard_link` to sibling `.tmp` + atomic rename, and fall back transparently to atomic byte copy whenever hard-linking is unavailable or returns `EXDEV`/`EPERM`.

## Verification Plan

1. Full Develop build (`cmake --build build -j 8`) + Shipping configure (`SKY_DEVELOP=OFF`, `SKY_BUILD_TEST=OFF`, `SKY_BUILD_TOOL=OFF`, `SKY_BUILD_SANDBOX=OFF`).
2. All CPU CTest suites (`ctest --test-dir build --output-on-failure -LE '^(gpu|locale)$'`), including new unit tests in `FrameworkTest`, `AuroraCookTest`, `AudioBuilderTest`, `EditorCoreTest`, `EditorShellTest`, and `SandboxProjectTest`.
3. All Python suites (`module_manifests.py --check`, `test_cmake_source_ownership.py`, `test_module_configuration.py`, `test_develop_configuration.py`, `test_stage3_packaging.py`, `test_animation_package.py`, `test_native_package_artifacts.py`, `test_pkg_packaging.py`, `run_asset_tool_package_tests.py`).
4. E2E cross-platform DDC verification script cooking `windows` then `macos` then `android`, asserting:
   - 100% DDC reuse for portable assets (`World`, `Material`, `Animation`, `Audio`, `Terrain`, `Vegetation`, `NaviMesh`, `PVS`) across all targets and PC-mesh reuse between `windows`/`macos` vs mobile-mesh separation on `android`;
   - `Intermediate/cooked/<target>/` contains exactly 1 product per UUID + valid `SCAT v1` `catalog.bin` and zero orphan files after deleting a source;
   - Unknown key in project `configs/cook_targets.jsonc` fails closed;
   - Single-read snapshot disk read count verified via instrumented VFS in `FrameworkTest`.
