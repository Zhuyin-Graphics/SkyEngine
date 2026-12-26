## Why

A full architectural review of SkyEngine's asset system, cook pipeline, and packaging workflow revealed foundational boundary and VFS defects that cannot be cleanly fixed with point patches: `NativeFileSystem` mutates the filesystem on read-only opens and truncates 32-bit `off_t` reads; Windows atomic file replacement fails on open reader handles; engine assets lacking committed `assets.jsonl` derive OS-dependent UUIDs (`\` vs `/`) while `AssetTool --migrate` corrupts unmigrated manifests; headless `AssetTool` loads runtime and render modules (`Weather.Render`, `Particle.World`, `Weather.World`, `JoltPhysicsModule`, `RecastNavigation`, `TerrainRender`, `Network.World`) because persistent metadata lives inside runtime targets; four hand-maintained module manifests drift (missing `SkyTerrain.Builder` in Editor, `VegetationRender` in `AssetTool`, and `Script` subsystem schema in `Script.Metadata`); `Aurora.Cook` breaks `SKY_MODULE_PACKAGING=static`; and offline builders plus `Aurora.ShaderCompiler` remain wired to shipping `Launcher` targets.

This change establishes Stage 1 of the clean-slate V3 asset architecture (with no backwards-compatibility baggage): hardening Core VFS/transaction primitives, enforcing canonical source identity and clean lock storage, separating pure `*.Metadata` owners from runtime modules, and enforcing strict role-based module manifests and shipping target boundaries before subsequent dependency-graph, DDC/cook-engine, bulk-I/O, and C++-packager stages build on top.

## What Changes

- **Core VFS & Positional I/O Hardening (`core`)**:
  - **BREAKING**: `NativeFileSystem(root)` SHALL NOT implicitly create directories on construction; directory creation becomes explicit via `CreateSubSystem(path, createDir=true)` or `NativeFileSystem::Create(root)`.
  - Enforce 64-bit positional offsets (`pread64`/`fstat64` or explicit `off_t` overflow guards) on Unix platforms and thread-local reusable Win32 `OVERLAPPED` events in `NativeFile::ReadRangeFromHandle` (eliminating per-call kernel event allocation).
  - Upgrade Windows `ReplaceFileAtomic` to attempt `SetFileInformationByHandle` (`FileRenameInfoEx` + `FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS`) before falling back to `MoveFileExW`, mapping transient sharing/access lock errors consistently.
- **Canonical Source Identity & Clean Authoring Locks (`assets`)**:
  - **BREAKING**: Remove legacy `(bundle, path)` identity migration (`AssetDataBase::MigrateLegacyIdentity`, `CalculateLegacyUuid`, and `AssetTool --migrate`).
  - Commit authoritative `assets.jsonl` manifests for all built-in engine assets (`assets/materials`, `assets/shapes`, `assets/textures`, `assets/splash`, `assets/fonts`), and normalize read-only fallback path hashing strictly via `NormalizeLogicalPath` (always `/` + mount ID) so Windows and POSIX never diverge.
  - Add ordered `AssetDataBase::AddMount(AssetMount, FileSystemPtr)` instead of hardcoding only `workspace` and `engine`.
  - Use `InstallFileNoReplace` in `AssetDataBase::MoveAsset` to eliminate TOCTOU destination clobbering.
  - Relocate authoring/manifest lockfiles out of tracked source directories into `<workspace>/.sky/locks/` (eliminating `*.jsonl.lock` and orphaned `*.authoring.lock` files inside `assets/`).
- **Strict 4-Role Module Architecture & Single Registry (`build`)**:
  - **BREAKING**: Split pure metadata/reflection/handler/persistent-schema ownership out of runtime modules into dedicated lightweight `*.Metadata` modules (`JoltPhysics.Metadata`, `RecastNavigation.Metadata`, `Terrain.Metadata`, `Vegetation.Metadata`, `Network.Metadata`), and relocate persistent component/subsystem schemas for `Particle` (into `Particle.Assets`), `Weather` (into `Weather.Metadata`), and `Script` (register `Script` persistent subsystem schema in `Script.Metadata`).
  - Remove runtime and render modules (`Weather.Render`, `Particle.World`, `Weather.World`, `JoltPhysicsModule`, `RecastNavigation`, `TerrainRender`, `Network.World`) from `AssetTool` manifests; add `SkyTerrain.Builder` to Editor and `Vegetation.Metadata` to `AssetTool`.
  - Migrate `Aurora.Cook`, `Aurora.Render.Editor`, and `SandboxModule` to `sky_add_module` + `REGISTER_MODULE_TAGGED` so `SKY_MODULE_PACKAGING=static` works uniformly across all engine modules.
  - Remove `Launcher` dependencies from all offline builders (`Aurora.Cook`, `JoltPhysics.Builder`, `SkyTerrain.Builder`, `SoftBody.Builder`), strictly gate builders under `SKY_DEVELOP`, and gate `Aurora.ShaderCompiler`'s `Launcher` dependency under `SKY_DEVELOP` so shipping game builds never pull Slang or offline builders on any platform.
  - **BREAKING**: Introduce `configs/modules.json` as the single declarative module role registry (`roles`: `metadata`, `runtime`, `builder`, `editor`), generating/validating host views (`modules_game.json`, `modules_editor.json`, `modules_asset_tool.json`, `modules_asset_audit.json`) with automated CMake and Python CI invariant checks.

## Capabilities

### New Capabilities

<!-- None: all requirements map to SkyEngine's canonical domains in openspec/capability-map.json. -->

### Modified Capabilities

- `core`: Non-mutating `NativeFileSystem` construction, 64-bit Unix `ReadRange`, thread-local Win32 overlapped events, and POSIX-semantics Win32 `ReplaceFileAtomic`.
- `assets`: Removal of legacy UUID migration, canonical `/` path identity with full committed engine `assets.jsonl`, dynamic multi-mount `AddMount`, non-clobbering `MoveAsset`, and `.sky/locks/` lockfile isolation.
- `build`: Pure `*.Metadata` module separation for all domains, single declarative `configs/modules.json` role registry with automated manifest generation/validation, uniform `sky_add_module` static registration, and strict `SKY_DEVELOP`-only gating for builders and `Aurora.ShaderCompiler` on `Launcher`.

## Impact

- **Core & Framework**: `engine/core/{include,src,platform}/file/*`, `engine/framework/{include,src}/asset/AssetDataBase.*`, `SourceManifestTransaction.h`, `tools/asset_tool/main.cpp`, `engine/sandbox/core/src/asset/AssetMutationService.cpp`.
- **Engine & Plugin Targets**: `engine/aurora/{cook,shader,editor}`, `engine/sandbox/module`, `engine/particle`, `engine/weather`, `engine/script`, `engine/network`, `plugins/{jolt,recast,terrain,vegetation,softbody}`.
- **Configs, Assets & Tooling**: `configs/modules.json` + generated/validated `configs/modules_*.json`, `assets/**/assets.jsonl`, `cmake/functions.cmake`, `python/tests/test_module_configuration.py`, `python/tests/test_cmake_source_ownership.py`.
- **Downstream Work**: Establishes clean VFS, identity, and pure metadata boundaries required before redesigning the dual dependency graph + `SPRD v3`/`catalog.bin`, unified `CookEngine` + DDC, `BulkIoService`, and C++ `AssetTool pack/audit` in subsequent changes under the `assets` and `build` capabilities.
