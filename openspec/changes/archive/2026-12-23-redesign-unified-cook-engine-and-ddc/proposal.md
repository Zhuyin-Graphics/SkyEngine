# Change: Redesign Unified Cook Engine, Reflected Target Configuration, and Content-Addressed Asset DDC (Stage 3)

## Why

Following the VFS/identity/metadata-role foundation (`2026-12-23-refactor-asset-vfs-identity-and-metadata-roles`) and dual-graph/`SPRD v3`/`SCAT v1` catalog overhaul (`2026-12-23-redesign-asset-dependency-graph-and-sprd-v3`), SkyEngine's offline and editor cook pipeline still carries five structural defects that cannot be patched cleanly:

1. **Bundle/Target concept aliasing & shadowing**: Four overlapping config files (`configs/asset_build_presets.json`, `configs/image_build_presets.json`, `configs/mesh_build_presets.json`, `engine/templates/game/configs/asset_cook.jsonc`) map platforms to multi-bundle arrays (`["common", "tex_pc"]`). Every portable asset is cooked twice, uncompressed textures in `common` shadow BC7/ASTC products in `tex_pc`/`tex_mobile` under first-match bundle lookup, and packaging closure pruning drops the compressed copy.
2. **Untyped preset drift & ignored keys**: Only `AuroraImageBuilder` exposes reflected settings, and even it drifts between `"block"` vs `"astcBlock"`, `"FAST"` vs `"fast"`, and `"unlimited"` vs `"0"`. `mesh_build_presets.json` carries dead `"meshlets"` keys and orphaned `"mesh_pc"`/`"mesh_mobile"` bundles, is parsed 3 times per reload, and is invisible to `CookKey` hashing. `AudioBuilder` hardcodes `AudioLoadMode::InMemory`.
3. **No real DDC & 5x–12x redundant disk reads**: `CookCache` only stores `.cookstate` skip records coupled to `products/<bundle>/` with no cached artifacts, so cross-platform portable reuse fails and `package_project.py::run_cook` destroys incremental skip state by renaming `products/` on every build. A single cold cook reads the source file 5–12 times across planning, `CookKey` hashing, `PrepareBuildInput`, `GatherBuildInputs`, and triple `CheckSource` guards.
4. **Split CLI vs Editor cook orchestration**: `AssetTool` implements DAG topological waves and `CookCache`, while Editor `AssetCookService` fires unordered cooks with zero cache reuse. `EditorAssetCatalog` reads `GetTargetSettings` instead of inherited target settings, `SandboxModule::Start` skips late-registered builder config validation, `SandboxModule::Shutdown` fails to drain cooks, `Assets -> Refresh` never rescans disk or reloads cook config, and `AssetMutationService` lacks `CommandService` Undo/Redo and pre-delete dependent warnings.
5. **Dead plumbing**: `ICookRunner` / `AssetManager::SetCookRunner`, write-only `AssetBuilderManager::SetInterMediateFs`, `EnsureAssetProductBundle`, and legacy `HashedAssetBundle`/`PackageAssetBundle` aliases remain unused in production while `MeshStatistics.cpp` hardcodes `products/<bundle>/`.

## What Changes

- **Single target config `configs/cook_targets.jsonc` & generic reflected settings codec**:
  - **BREAKING**: Retire and delete `configs/asset_build_presets.json`, `configs/image_build_presets.json`, `configs/mesh_build_presets.json`, `engine/templates/game/configs/asset_cook.jsonc`, and `CookConfig` `bundles`/`presets`/`distributions`/`platforms` concepts.
  - Introduce `configs/cook_targets.jsonc` (engine defaults with `base` / `pc_base` / `mobile_base` abstract inheritance and concrete `windows`, `macos`, `linux`, `ios`, `android`, `harmonyos` targets, deep-merged with optional project `configs/cook_targets.jsonc`).
  - Add `CookSettingsCodec` in `Framework` driving strict JSONC parsing, inheritance merge, sparse per-asset `assets.jsonl` `cook.settings[target]` overlay, deterministic canonical byte serialization for `CookKey`, baseline diffing, and `ReflectedFormView` binding from one reflected struct per domain. Reject unknown keys and invalid enum/range values fail-closed.
  - Migrate `AuroraImageBuilder` (`"image"` -> `ImageCookSettings`, fixing `block`/`quality`/`maxSize` drift and removing bundle redirection), `AuroraMeshBuilder` / `AuroraProceduralMeshBuilder` / `AuroraSkinRigBuilder` / `SoftBodyBuilder` (`"mesh"` -> `MeshCookSettings`, deleting `MeshBuildPresets` & `DefinitionMeshPresets()`, wiring LOD config into procedural/skinrig optimizers, fixing `MeshStatistics.cpp`), and `AudioBuilder` (`"audio"` -> `AudioCookSettings`).
- **Content-addressed local DDC (`cache/ddc/v1/`) & pure target materialization (`Intermediate/cooked/<target>/`)**:
  - **BREAKING**: Replace `CookCache` (`.cookstate` + `ReclaimOrphanProducts`) with `AssetDdc` (`<workspace>/cache/ddc/v1/`, optional read-only shared mirrors & `--ddc`/`SKY_ASSET_DDC_DIR` override, atomic publication, corrupt-entry self-healing, bounded LRU GC matching `ShaderLocalCache`).
  - Compute portable `SKY_COOK_V3` `CookKey`s using canonical reflected settings bytes and workspace-relative logical input paths; store multi-product blobs plus `GeneratedAssetManifest` in DDC so portable assets achieve 100% cross-platform hit rates across targets.
  - Materialize each concrete target cleanly into `<workspace>/Intermediate/cooked/<target>/` (1 UUID = 1 `SPRD v3` product + 1 `SCAT v1` `catalog.bin`, reconciling exact active product sets on full cooks to eliminate orphans).
- **Single-read `SourceSnapshot` & unified C++ `CookEngine`**:
  - Introduce session-scoped `SourceSnapshot` reading primary sources and deduplicated auxiliary/upstream source files once into immutable buffers with one SHA-256 computation, outside `mutationMutex`/`configMutex`.
  - Introduce `CookEngine` in `Framework` driving both `AssetTool` (`--cook-all`, `--cook-ids`, `--target`/`--platform`, `--ddc`, `--force-recook`) and Editor `AssetCookService` through identical DAG wave scheduling, DDC lookup/store, and target materialization.
  - Remove dead `ICookRunner`, `AssetManager::SetCookRunner`, `EnsureAssetProductBundle`, `HashedAssetBundle`/`PackageAssetBundle` aliases, and write-only `AssetBuilderManager::SetInterMediateFs`.
- **Sandbox Editor unification & authoring ergonomics**:
  - Route `AssetCookService` through `CookEngine::RunAsync` (gaining DDC incremental skip and DAG waves) and drain cooks cleanly in `SandboxModule::Shutdown`.
  - Mount `Intermediate/cooked/<activeTarget>/` in `SandboxModule` and dev `GameApplication`, reload & validate `cook_targets.jsonc` in `SandboxModule::Start`, and make `Assets -> Refresh` perform full disk rescan + cook-config reload + stale cook-state invalidation.
  - Fix `EditorAssetCatalog` & `AssetViewerWidget` to resolve inherited target baselines via `CookConfig` + `AssetBuilderManager` so Image, Mesh, and Audio cook settings edit cleanly in `ReflectedFormView` with target baseline reset.
  - Wire `AssetMutationService` Move/Rename, Duplicate, and Delete through `CommandService` (`UndoCommand`) and add pre-delete dependent checks (`FindDependents`) surfacing referencing assets before deletion.
- **Stage 3 -> Stage 5 packaging bridge**:
  - Update `python/package_project.py` (`run_cook`, `stage_bundles`) and packaging tests so `run_cook` cooks directly into `Intermediate/cooked/<target>/` via DDC without renaming `products/`, and `stage_bundles` stages the single materialized `<target>` directory cleanly until C++ `AssetTool pack` replaces `package_project.py` in the subsequent packaging stage.

## Impact

- **Affected specs**: `assets`, `audio`, `editor`, `build`.
- **Affected code**:
  - `configs/cook_targets.jsonc` (new), `engine/templates/game/configs/cook_targets.jsonc` (new), deletion of `configs/{asset,image,mesh}_build_presets.json` and `engine/templates/game/configs/asset_cook.jsonc`.
  - `engine/framework/{include,src}/framework/asset/` (`CookConfig`, `CookSettingsCodec`, `AssetDdc`, `SourceSnapshot`, `CookEngine`, `AssetBuilder`, `AssetBuilderManager`, `AssetManager`, `AssetProductBundle`, `AssetDataBase`, `GameApplication`; delete `CookCache.{h,cpp}`, `ICookRunner.h`).
  - `engine/aurora/cook/{image,mesh}/` (`AuroraImageBuilder`, `ImageCookSettings`, `AuroraMeshBuilder`, `AuroraProceduralMeshBuilder`, `AuroraSkinRigBuilder`, `MeshBuildConfig`, `MeshStatistics`, `AuroraCookModule`).
  - `plugins/softbody/builder/`, `plugins/audio/builder/`, and remaining domain builders standardized on target output.
  - `tools/asset_tool/main.cpp`, `engine/sandbox/{core,module,shell,test}/`, `python/package_project.py`, `python/tests/`.
