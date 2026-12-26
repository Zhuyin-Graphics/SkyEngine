# Design: C++ Packager (`SKYPGK2`), Shader Usage Emitter, ExportPreset Parity, and 6-Platform Delivery Gates (Stage 5)

## Architecture Overview

Stage 5 completes the V3 asset architecture by moving every binary/semantic packaging concern into C++ (`Core`, `Framework`, `AssetTool`), eliminating Python binary/enum duplication, hardening six-platform runtime filesystem isolation, and closing every Shipping compiler/builder leak across Windows, macOS, Linux, iOS, Android, and HarmonyOS.

```
Authoring + Cooked Target + Staged Shaders
  │
  ├─► AssetTool --cook-all --target <cookTarget> --project <p> --engine <e>
  │      └─► Intermediate/cooked/<cookTarget>/ (SPRD v3 + SCAT v1 catalog.bin)
  │
  ├─► module_resources.py stage + AssetTool --emit-shader-usage <usage.json>
  │      ├─ Reads GlobalVariantLayout (pipeline_variants.slang) + module resources.json
  │      ├─ Reads all cooked MaterialAssetData (SPRD v3) via C++ MaterialPropertyValue
  │      └─ Expands ScenePipelineRequests (SHADOWS/IBL) x vertex schema (SKINNED/INSTANCED)
  │            └─► ShaderCookTool --ddc <project>/cache/shaders -> Intermediate/shaders/<dist>/
  │
  ├─► AssetTool pack --project <p> --engine <e> --cooked <dir> --shaders <dir> --out <dest> --preset <name>
  │      ├─ Loads fixed C++ ExportPresets (defaults, typed cacheVariables, cookTarget, extraRoots, chunks)
  │      ├─ Selects primary .world roots via C++ scene::IsAuxiliarySceneLayerPath + DetectWorldFileKind
  │      ├─ Computes SCAT v1 closure (strong + soft AssetRefs) & assigns non-overlapping chunks
  │      ├─ Optional --verify-payloads via *.Metadata handlers (AssetManager::LoadAsset)
  │      ├─ Stages clean configs/ + products/catalog.bin + closure .bin + products/shaders/
  │      └─ Writes SKYPGK2 <group>NNN.pkg + unified package.meta via C++ PackageWriter (pkg mode)
  │
  ├─► AssetTool audit --package <dest> [--verify-payloads] [--shipping]
  │      └─ Mounts via real runtime CreateBundleFileSystem (read-only) & verifies end-to-end
  │
  └─► Thin python/package_project.py
         ├─ Configures native build with explicit -DSKY_DEVELOP=OFF for Shipping
         └─ Runs unified 6-platform verify_packaged_output gate (ZIP_STORED + zero leaks)
```

## Key Design Decisions

### 1. Shared `SKYPGK2` Format (`PackageFormat.h`) & C++ `PackageWriter`
- `engine/core/include/core/file/PackageFormat.h` is the single source of truth for reader (`PackageFileSystem`) and writer (`PackageWriter`):
  - `PKG_MAGIC = "SKYPGK2\0"`, `PKG_FORMAT_VERSION = 2`, `PKG_HEADER_SIZE = 48`, `PKG_ALIGNMENT = 16`, `PKG_MAX_VOLUMES = 999`, `PKG_MAX_ENTRIES = 4000000`, `PKG_MAX_TOC_BYTES = 256 MiB`, `PKG_META_FILENAME = "package.meta"`.
  - Shared `ComputeCrc32`, `ComputePackageGroupId(packageId, groupName)` (64-bit FNV-1a of `<packageId>:<groupName>`), `FormatPackageIdHex`, `IsCanonicalPackageTocPath`, and ASCII lowercase normalization for case-collision checks.
- Binary volume layout matches the proven 48-byte little-endian header + 16-byte-aligned entry payloads + CRC32-checked TOC, upgraded to `SKYPGK2\0` v2 so legacy v1 containers fail closed explicitly.
- `package.meta` JSON v2 lists all delivery groups atomically:
  ```json
  {
    "formatVersion": 2,
    "packageId": "com.example.game",
    "groups": [
      {
        "name": "base",
        "packageId": "0123456789abcdef",
        "volumeCount": 1,
        "volumes": [
          { "file": "base001.pkg", "size": 12345, "entries": 42 }
        ]
      }
    ]
  }
  ```
- Both `PackageWriter` and `PackageFileSystem::Create` reject duplicate paths **case-insensitively** across all groups and volumes, reject symlinks and path traversals, and fail closed with full temporary cleanup on error.

### 2. Read-Only `NativeFileSystem` & Six-Platform `BundleFS` / `UserDataFS` Isolation
- `NativeFileSystem` gains `bool readOnly = false` (`NativeFileSystem(const FilePath &path, bool createDir = false, bool readOnly = false)`), propagated to `CreateSubSystem`. Read-only instances return `IsReadOnly() == true` and reject all mutating APIs (`CreateOrOpenFile`, `Rename`, `WriteFileExclusive`, `ReplaceFileAtomic`, `RemoveFile`, `AcquireFileLock`, `CreateSubSystem(..., true)`).
- `PlatformBase::GetBundleFileSystem()` and `IOSPlatform::GetBundleFileSystem()` pass `new NativeFileSystem(path, false, /*readOnly=*/true)` to `CreateBundleFileSystem(...)`. In loose packaged mode, `BulkIoService` treats the bundle as read-only immutable storage (no `.bulk_gen/` directory created inside `.app/Contents/Resources` or `Program Files`, preserving Apple code signatures and iOS read-only bundles).
- `PlatformBase` / `Platform` adds `GetUserDataPath()` and `GetUserDataFileSystem()` returning a writable per-user app data root on all 6 platforms:
  - macOS: `~/Library/Application Support/SkyEngine/<AppName>/`
  - Windows: `%LOCALAPPDATA%\SkyEngine\<AppName>\` (UTF-8 via `Utf16ToUtf8`, dynamic path length, also fixing `GetUserConfigPath()` UTF-8 conversion)
  - Linux: `$XDG_DATA_HOME/SkyEngine/<AppName>/` or `$HOME/.local/share/SkyEngine/<AppName>/`
  - iOS: `<Sandbox>/Library/Application Support/SkyEngine/` (fallback `GetInternalPath()`)
  - Android: `GetInternalPath()` (`internalDataPath`)
  - HarmonyOS: `GetInternalPath()` (`filesDir`)
- `GameApplication`:
  - `OpenGameConfig(workFs, bundleFs, bool allowWorkOverride)`: when `allowWorkOverride == false`, reads `configs/modules_game.json` exclusively from `bundleFs`.
  - In Shipping (`!SKY_DEVELOP`): `--project` is rejected; `workFs` mounts writable `GetUserDataFileSystem()` (never `GetBundlePath()`); `OpenGameConfig` passes `allowWorkOverride = false` so writable user data or loose sibling files can never shadow packaged `configs/modules_game.json`.
  - In Develop (`SKY_DEVELOP`): `--project` remains supported (`workFs` = project dir, `allowWorkOverride = hasProject`); packaged runs without `--project` still isolate `workFs = GetUserDataFileSystem()` and pass `allowWorkOverride = false`.
  - `MountProductBundles`: packaged builds mount `bundleFs->CreateSubSystem("products", false)` directly when `products/catalog.bin` exists (failing closed if missing, retiring `products/bundles.json`).

### 3. `ExportPreset` Schema & Reflection Parity
- `configs/export_preset.schema.json` and `sky::ExportPreset` replace retired `bundles` with:
  - `cookTarget` (`std::string`, empty defaults to `platform`)
  - `extraRoots` (`std::vector<std::string>`, logical asset paths, canonical UUIDs, or trailing-`/` prefixes)
  - `chunks` (`std::vector<ExportPresetChunkRule>`, each `{ std::string name; std::vector<std::string> roots; std::vector<std::string> pathPrefixes; }`, reflected for `ReflectedFormView` and validated: `[a-z0-9_-]+`, not `"base"`/`"shaders"`, unique)
- `ExportPreset.cpp`:
  - `cacheVariables` accepts JSON `string`, `bool` (`true` -> `"ON"`, `false` -> `"OFF"`), `int64`/`uint64`, and finite `double`, rejecting `null`/array/object fail-closed.
  - `ExportPresets` parses both bare arrays `[...]` and `{"defaults": {...}, "presets": [...]}` (applying `defaults` onto every preset before preset-specific fields and preserving `hasDefaults`/`defaults` on `Save`).
  - `shaderTargets` is validated against platform support unconditionally; `shaderEnvironments[].options` are sorted and deduplicated canonically.

### 4. C++ `AssetTool` (`--emit-shader-usage`, `pack`, `audit --package`)
- `tools/asset_tool/CMakeLists.txt` links pure CPU static libraries (`Content.Assets.Static`, `Aurora.Assets.Static`, `Aurora.Pipeline.Static`, `Aurora.Core.Static`, `Framework`) — zero GPU device, zero `Aurora.Adaptor`/`Aurora.Render`, zero duplicate reflection registration (`Aurora.Metadata` remains sole reflection owner).
- **`ShaderUsageEmitter`**:
  - Parses staged `aurora/config/pipeline_variants.slang` into `GlobalVariantLayout`.
  - Collects declared `programs` from `engine/*/resources.json`, enabled `plugins/*/plugin.json`, project `resourceModules`, transitive `dependencies`, and optional `<project>/configs/shader_requirements.json`.
  - Enumerates every `AuroraMaterial` entry in `<cooked>/catalog.bin`, decodes `MaterialAssetData` (`SPRD v3`), inspects VS/FS schemas via `ShaderCompanion` / `ShaderVariantGen`, maps `MaterialPropertyValue` directly via `std::get_if<uint32_t|int32_t|bool>`, and expands each technique across all `ScenePipelineRequests(globalLayout.schema)` (`{}`, `SHADOWS`, `IBL`, `SHADOWS+IBL`) and declared vertex-domain feature combinations (`SKINNED`, `INSTANCED`).
  - Emits canonical `ShaderUsageCollector` v3 JSON and `distribution.json` v2 (using `DefaultShaderEnvironment` + preset overrides + `NormalizeShaderEnvironment`).
- **`PackageCommand` (`AssetTool pack`)**:
  - Computes primary `.world` roots via `scene::IsAuxiliarySceneLayerPath` + `DetectWorldFileKind` (also fixing `WorldBuilder.cpp` `.payload.world` classification and `Request` path guard), validates `defaultScene` inclusion, adds `extraRoots`, computes full `SCAT v1` dependency closure (strong + soft), and assigns non-overlapping chunk IDs (`0 = base`, `1..N = custom chunks`, shared assets stay in `base`).
  - Stages clean `configs/` (stripping `Aurora.ShaderCompiler`, `Aurora.Cook`, and `*.Builder` in Shipping and stamping `defaultScene`), `products/` (closure `.bin` + pruned `SCAT v1` `catalog.bin` with `chunkId`s), and `products/shaders/` (validated v2 `distribution.json` + target `index.bin`/blobs).
  - Runs optional `--verify-payloads` through `configs/modules_asset_audit.json` (`*.Metadata` only) and writes `SKYPGK2` `.pkg` volumes + `package.meta` via `PackageWriter` in Shipping `pkg` mode.
- **`PackageAudit` (`AssetTool audit --package`)**:
  - Mounts the packaged directory through real runtime `CreateBundleFileSystem(new NativeFileSystem(dir, false, true))` and verifies container integrity, `configs/modules_game.json` Shipping hygiene, `SCAT v1` `catalog.bin` closure completeness, every `SPRD v3` prefix/header/bulk checksum & optional full `AssetManager::LoadAsset` decode, shader `distribution.json` + `index.bin`, and zero forbidden Shipping files.

### 5. Shipping CMake Gating & Thin `python/package_project.py`
- `engine/aurora/shader/CMakeLists.txt` gates `slang`, `dxcompiler`, and `Aurora.ShaderCompiler.Static` on `SKY_DEVELOP OR SKY_BUILD_TEST OR SKY_BUILD_TOOL`, and gates `ShaderHeaderTool`/`ShaderCookTool` on `NOT SKY_MOBILE AND (SKY_DEVELOP OR SKY_BUILD_TOOL)`.
- Mobile-incompatible `*.Builder` targets are gated on `SKY_DEVELOP AND NOT SKY_MOBILE`.
- `python/pkg_archive.py` and `python/shader_project.py` are deleted; `python/package_project.py` orchestrates `AssetTool` + `ShaderCookTool` + native platform builds (passing explicit `-DSKY_DEVELOP=OFF -DSKY_BUILD_TOOL=OFF -DSKY_BUILD_SANDBOX=OFF -DSKY_BUILD_TEST=OFF` for Shipping presets, adding HarmonyOS `nativeLib.filter.excludes` and Android AGP 8 `packaging.jniLibs.excludes`) and executes a unified 6-platform `verify_packaged_output` gate checking `package.meta` + `.pkg` volumes, `ZIP_STORED` storage inside APK/HAP, and zero compiler/builder/shader-source leaks.
