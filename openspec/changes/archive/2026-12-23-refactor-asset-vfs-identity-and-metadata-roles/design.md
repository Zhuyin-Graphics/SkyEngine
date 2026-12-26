## Context

SkyEngine's asset system, cook pipeline, and multi-platform packaging workflow underwent an end-to-end review (`main`, 2026-12-22) that identified seven structural root causes spanning Core VFS, source identity, module layering, dependency modeling, cook/DDC caching, runtime bulk I/O, and C++/Python packaging duplication. Rather than layering incremental compatibility patches over conflicting abstractions, the user approved a clean-slate V3 redesign executed across five ordered architectural stages with no backwards-compatibility constraints.

This document specifies **Stage 1 (`refactor-asset-vfs-identity-and-metadata-roles`)**: the foundational layer that fixes VFS/I/O semantics, establishes canonical OS-independent source identity and lock isolation, cleanly separates pure `*.Metadata` modules from runtime/render/builder modules, enforces uniform static/dynamic module registration, and locks down build-time module roles via a single declarative registry (`configs/modules.json`). All subsequent V3 stages (dual dependency graph + `SPRD v3`/`SCAT v1`, unified C++ `CookEngine` + DDC, `BulkIoService` + non-blocking hot reload, and C++ `AssetTool pack/audit`) depend on these foundations.

Repository constraints honored throughout (`AGENTS.md`):
- No `throw` or `try/catch`; explicit `FileOperationStatus` / `ProductStatus` / `FileReadResult` returns.
- No `dynamic_cast`; explicit type traits, interfaces, and exclusive `END` enum bounds.
- Process-shared registries inherit `sky::Singleton<T>`; each reflected type/asset handler has exactly one process-once metadata owner (no `once_flag`/`static bool` guards).
- Strict module dependency direction: `core <- adaptor / editor / builder` and `plugin -> engine`; single compilation owner per production `.cpp`.

## Goals / Non-Goals

**Goals:**
- Make `NativeFileSystem` non-mutating on construction/read-only sub-views, 64-bit-safe for positional Unix reads, lock-friendly for Windows hot-reload file replacement, and free of per-call kernel event allocation in Win32 `ReadRange`.
- Eliminate OS-dependent fallback UUIDs and legacy migration code (`--migrate` / `CalculateLegacyUuid`); commit `assets.jsonl` for all built-in engine assets; support extensible ordered mounts via `AssetDataBase::AddMount`; move authoring/manifest lockfiles out of tracked source trees into `.sky/locks/`; eliminate TOCTOU overwrites in `MoveAsset`.
- Achieve pure metadata/runtime/builder/editor separation across every engine subsystem and plugin so `AssetTool` and product audit load **zero** runtime, world, or render modules, and shipping `Launcher` targets link **zero** offline builders or `Aurora.ShaderCompiler`.
- Unify all engine/plugin modules on `sky_add_module` + `REGISTER_MODULE_TAGGED` so `SKY_MODULE_PACKAGING=static` includes `Aurora.Cook`, `Aurora.Render.Editor`, and `SandboxModule`.
- Replace four hand-maintained drifting module manifests with one declarative registry (`configs/modules.json`) and automated generation + CI invariant checks.

**Non-Goals:**
- Redesigning `SPRD v2`/`SPDI v1` into `SPRD v3`/`SCAT v1`, replacing `PersistentReferenceCollector` with `ReflectionVisitor`, or splitting `BuildInputManifest` from runtime references (belongs to the next `assets` stage).
- Replacing `CookConfig`/`CookCache`/multi-bundle overlays with `cook_targets.jsonc` + content-addressed DDC + unified `CookEngine` (belongs to the subsequent `assets` cook stage).
- Replacing `AssetBase::bulkFile` with `BulkIoService` or refactoring `LoadAssetClosureAsync` / `SceneAssetSource` (belongs to the runtime I/O stage).
- Moving `.pkg` writing or shader-usage emission from Python into C++ `AssetTool` (belongs to the packaging stage).

## Decisions

### Decision 1: Non-Mutating `NativeFileSystem` + Explicit Creation API
- **Choice**: Remove unconditional `fsRoot.MakeDirectory()` from `NativeFileSystem::NativeFileSystem(const FilePath &root)`. Directory creation occurs only via explicit `NativeFileSystem::Create(const FilePath &root)` (or `NativeFileSystem::CreateSubSystem(path, true)` when `createDir == true`). Read-only callers (`CreateSubSystem(path, false)`, `ProductAudit`, `GameApplication` bundle probing, `AssetBuilderManager` config probing) never create directories on disk.
- **Alternative Considered**: Adding a `bool createIfMissing = true` default parameter to the constructor. Rejected because preserving a mutating default keeps silent side effects in existing callers and breaks the clean-slate contract.

### Decision 2: 64-Bit Unix Positional Reads & Zero-Allocation Win32 Overlapped Reads + POSIX Rename
- **Choice**:
  - On Unix (`engine/core/platform/unix/file/NativeFilePlatform.cpp`), use `pread64`/`fstat64` where available (Linux/Android/OHOS) or compile with `_FILE_OFFSET_BITS=64` + explicit `static_cast<uint64_t>(std::numeric_limits<off_t>::max())` overflow rejection returning `FileReadError::OutOfRange` before casting to `off_t`.
  - On Windows (`engine/core/platform/windows/file/NativeFilePlatform.cpp`), cache a thread-local RAII Win32 manual-reset `HANDLE` event (`thread_local`) for `OVERLAPPED` `ReadFile` calls instead of calling `CreateEventW`/`CloseHandle` per `ReadRange`.
  - On Windows (`engine/core/platform/windows/file/FileTransactionPlatform.cpp`), implement `ReplaceFileAtomic` by opening the staged source with `DELETE | SYNCHRONIZE` and attempting `SetFileInformationByHandle(..., FileRenameInfoEx, ...)` with `FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS`, falling back to `MoveFileExW(..., MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)` on older filesystems where `FileRenameInfoEx` returns `ERROR_INVALID_FUNCTION` / `ERROR_NOT_SUPPORTED`; map `ERROR_ACCESS_DENIED` on locked rename targets when sharing violations occur cleanly so retry loops handle transient contention.
- **Alternative Considered**: Keeping `MoveFileExW` and retrying in callers. Rejected because `MoveFileExW` fundamentally cannot atomically replace a file while an open read handle exists on Windows even with `FILE_SHARE_DELETE`.

### Decision 3: Canonical Source Identity, Extensible Mounts & `.sky/locks/` Lock Storage
- **Choice**:
  - Delete `AssetDataBase::MigrateLegacyIdentity`, `AssetDataBase::CalculateLegacyUuid`, `migrationMode`, and `AssetTool --migrate` outright (no backwards compatibility needed).
  - Commit `assets.jsonl` for all remaining built-in engine directories (`assets/textures`, `assets/splash`, `assets/shapes` missing `box.glb`/`plane.glb`, `assets/fonts`).
  - Update `AssetDataBase::CalculateUuidByPath(mount, path)` (used only if an untracked read-only mount is scanned) to compute `NormalizeLogicalPath` (`/` separators) + `mount` ID before hashing, eliminating Windows `\` vs POSIX `/` divergence.
  - Expose `AssetDataBase::AddMount(AssetMount mount, FileSystemPtr fs)` (replacing the hardcoded 2-element `RebuildMounts()` assumption while keeping `SetWorkSpaceFs`/`SetEngineFs` convenience wrappers delegating to the ordered mount list).
  - Replace `fs->Rename(from, to)` in `AssetDataBase::MoveAsset` with `fs->InstallFileNoReplace(from, to)` so externally created destination files are never silently clobbered.
  - Route manifest locks (`SourceManifestTransaction.h`) and authoring locks (`AssetMutationService.cpp`) into `<workspace>/.sky/locks/<sha256(mount + ":" + canonicalDir)>.lock` (falling back to OS temp dir if no writable workspace root is configured), keeping tracked `assets/` trees free of `*.jsonl.lock` and `*.authoring.lock` files.
- **Alternative Considered**: Keeping `assets.jsonl.lock` inside source directories and adding `*.authoring.lock` to `.gitignore`. Rejected because lockfiles inside tracked asset directories break clean source scans, confuse external VCS/sync tools, and fail on read-only mounts or overlay directories.

### Decision 4: Pure `*.Metadata` Owners for Every Domain (Zero Runtime Modules in `AssetTool`)
- **Choice**: Every engine subsystem and plugin exposes a dedicated pure metadata module whose `RegisterMeta()` owns all `SerializationContext` type reflections, `AssetHandler` registrations, persistent component data registrations, and `WorldSubSystemRegistry::RegisterPersistentSchema` entries, linking **only** `Core`, `Framework`, and pure data/codec static libs (never third-party physics/nav/audio engines, `World` sessions, or `Aurora` render adaptors):
  - **New pure metadata modules**:
    - `JoltPhysics.Metadata` (`plugins/jolt/metadata/`): links `JoltPhysics.AssetCodec.Static`, `Physics`, `Framework` (zero `3rdParty::jolt`); owns `RegisterPhysicsAssets()`, `PhysicsBodyComponentData`/`PhysicsBodyComponent` persistent schema, and `PhysicsSubSystemConfig` + `RegisterPersistentSchema("Physics", ...)`. `JoltPhysicsModule` depends on `JoltPhysics.Metadata` and owns only `JoltBackend` + `PhysicsSystem` runtime factory.
    - `RecastNavigation.Metadata` (`plugins/recast/metadata/`): links `RecastNavigation.Shared.Static`, `Navigation`, `Framework` (zero `3rdParty::recast`); owns `NaviMeshData`/`NaviMeshSourceData`/`NavigationSubSystemConfig` reflection, navigation persistent component schemas, `RegisterPersistentSchema("Navigation", ...)`, and `AssetHandler<NaviMesh>`. `RecastNavigation` depends on `RecastNavigation.Metadata` and owns only `RecastNaviMapFactory` + `NavigationSystem` runtime factory.
    - `Terrain.Metadata` (`plugins/terrain/metadata/`): links `Terrain.Assets.Static` (extracted pure asset/component-data target from `Terrain.Static`), `Terrain`, `Framework`; owns `TerrainAsset` handler + `TerrainComponent` persistent schema. `TerrainRender` depends on `Terrain.Metadata` and owns runtime terrain subsystem/field integration.
    - `Vegetation.Metadata` (`plugins/vegetation/metadata/`): links `Vegetation.Assets.Static` (extracted pure asset/component-data target from `Vegetation.Static`), `Vegetation`, `Framework`; owns `VegetationAsset` handler + `VegetationComponent` persistent schema. `VegetationRender` depends on `Vegetation.Metadata`.
    - `Network.Metadata` (`engine/network/metadata/` or `engine/network/adaptor` split target `Network.Metadata.Static` + `Network.Metadata`): links `Network`, `Framework`; owns network persistent component/subsystem reflection. `Network.World` depends on `Network.Metadata` and owns only `NetworkWorldSubSystem` registration.
  - **Existing metadata modules completed**:
    - `Particle.Assets`: absorb persistent `ParticleComponentData` and `ParticleCueComponentData` reflection + persistent component schemas from `Particle.World`.
    - `Weather.Metadata`: absorb persistent `WeatherVolumeComponentData` reflection + `Weather` persistent subsystem schema from `Weather.World` / `Weather.Render`.
    - `Script.Metadata`: register `WorldSubSystemRegistry::RegisterPersistentSchema("Script", ...)` alongside `ScriptComponent::Reflect`.
  - **Result**: `AssetTool` drops `Weather.Render`, `Particle.World`, `Weather.World`, `JoltPhysicsModule`, `RecastNavigation`, `TerrainRender`, and `Network.World`, loading strictly `*.Metadata` + `*.Builder` (and optional `SkyUsd.Exporter`).
- **Alternative Considered**: Keeping metadata inside runtime modules (`JoltPhysicsModule`, `RecastNavigation`, `TerrainRender`, `Network.World`) and just adding `VegetationRender` to `modules_asset_tool.json`. Rejected because it violates `AGENTS.md` headless tool boundaries, forces `AssetTool` to link/load heavy runtime backends (`Jolt`, `Recast`, `Aurora.Adaptor`), and prevents running payload-decoding `AssetTool audit` without runtime engines.

### Decision 5: Uniform `sky_add_module` + Strict `SKY_DEVELOP` Gating on Builders and `Aurora.ShaderCompiler`
- **Choice**:
  - Convert `Aurora.Cook` (`engine/aurora/cook/CMakeLists.txt`, `AuroraCookModule.cpp`), `Aurora.Render.Editor` (`engine/aurora/editor/CMakeLists.txt`), and `SandboxModule` (`engine/sandbox/module/CMakeLists.txt`) from `sky_add_library(... SHARED)` + `REGISTER_MODULE` to `sky_add_module` + `REGISTER_MODULE_TAGGED`.
  - Remove `Launcher` from `sky_add_dependency` / `plugin.json` for every offline builder (`Aurora.Cook`, `JoltPhysics.Builder`, `SkyTerrain.Builder`, `SoftBody.Builder`) — builders attach strictly to `SandboxEditor` and `AssetTool`, and their `add_subdirectory(builder)` gates require `SKY_DEVELOP` (tests needing builder static libraries link `*.Builder.Static` directly without building runtime builder modules under `SKY_DEVELOP=OFF`).
  - Gate `sky_add_dependency(TARGET Aurora.ShaderCompiler DEPENDENCIES Launcher ...)` behind `if (SKY_DEVELOP)` (leaving `SandboxEditor` and `AssetTool` gated by `SKY_DEVELOP`), and mark `Aurora.ShaderCompiler` in `configs/modules.json` with `"buildOption": "SKY_DEVELOP"` (or role `develop_runtime`) so shipping `Launcher` builds across Windows, Linux, macOS, iOS, Android, and HarmonyOS never link or package Slang / `dxcompiler`.

### Decision 6: Single Declarative Module Registry (`configs/modules.json`) & Automated Manifest Generation/Validation
- **Choice**:
  - Author `configs/modules.json` as the single source of truth declaring every module's `name`, `roles` (`metadata`, `runtime`, `builder`, `editor`, `develop_runtime`, `exporter`), `buildOption`, `dependencies`, and `optionalDependencies`.
  - Provide a deterministic Python generator/validator (`python/module_manifests.py`) that emits and checks `configs/modules_game.json` (`metadata` + `runtime` + `develop_runtime` gated by `SKY_DEVELOP`), `configs/modules_editor.json` (`metadata` + `runtime` + `develop_runtime` + `builder` + `editor` + `exporter`), `configs/modules_asset_tool.json` (`metadata` + `builder` + `exporter`), and `configs/modules_asset_audit.json` (`metadata` only, preparing for Stage 5 deep payload auditing while staying zero-runtime/zero-builder).
  - Wire CTest (`python/tests/test_module_configuration.py`) and CMake checks so CI fails immediately if:
    1. Generated manifests drift from `configs/modules.json`;
    2. Any `builder` or `editor` module appears in `modules_game.json` or depends on `Launcher`;
    3. Any `runtime`, `render`, or `editor` module appears in `modules_asset_tool.json` or `modules_asset_audit.json`;
    4. Any `sky_add_module` / `plugin.json` module is missing from `configs/modules.json` or violates `AGENTS.md` single-owner/static-registration rules.
- **Alternative Considered**: Hand-editing the 4 JSON files and adding ad-hoc assertions to `test_module_configuration.py`. Rejected because manual duplication across 4 manifests already caused `SkyTerrain.Builder` to vanish from Editor and `VegetationRender` to vanish from `AssetTool`.

## Risks / Trade-offs

- **[Risk] Splitting `*.Metadata` modules could leave duplicate reflection calls if both old runtime module and new metadata module invoke `Reflect()`** → Mitigation: Move all `Reflect()` / `RegisterAssetHandler()` / `RegisterPersistentSchema()` calls cleanly out of the runtime module into `*.Metadata::RegisterMeta()`, verify `SerializationContext` duplicate-registration hard asserts fire on any overlap, and run every module/plugin unit test suite.
- **[Risk] Removing implicit `MakeDirectory()` from `NativeFileSystem` constructor may surface callers that relied on constructor side effects** → Mitigation: Audit all `new NativeFileSystem(...)` and `CreateSubSystem(..., false)` call sites across `engine/`, `plugins/`, `tools/`, and tests; explicitly switch write-root initializers (`Intermediate`, `products`, `cache`, test temp roots) to `NativeFileSystem::Create(...)` or `CreateSubSystem(..., true)`.
- **[Risk] Moving lockfiles into `.sky/locks/` changes where `SourceManifestTransaction` acquires locks in unit tests that create standalone `NativeFileSystem` without a workspace root** → Mitigation: Allow `AssetIndexFileCache` / `AssetDataBase` to accept an explicit lock root (defaulting to `<workspace>/.sky/locks/`, falling back to a sibling `.sky-locks/` or OS temp hash path when no workspace root is mounted in isolated tests), while never placing lockfiles inside source asset subdirectories.
- **[Risk] Active change `add-physics-collider-authoring` also touches `plugins/jolt/`** → Mitigation: Keep `plugins/jolt/shared/` (`JoltPhysics.AssetCodec.Static`) API intact and place the new `JoltPhysics.Metadata` module cleanly in `plugins/jolt/metadata/` without refactoring Jolt collider authoring internals.
- **[Risk] Updating `configs/modules_asset_audit.json` from `[]` to `metadata`-only modules changes static/dynamic link requirements for audit-only builds** → Mitigation: Keep `modules_asset_audit.json` strictly restricted to lightweight `*.Metadata` modules (zero `3rdParty::jolt`/`recast`/`assimp`/`slang`/RHI backends) and update `tools/asset_tool/CMakeLists.txt` and `test_module_configuration.py` accordingly.
