# Proposal: Redesign C++ Packager, Shader Usage Emitter, ExportPreset Parity, and 6-Platform Delivery Gates (Stage 5)

## Why

Stages 1–4 unified source identity, `SPRD v3` / `SCAT v1` products, `CookEngine` + content-addressed DDC, and handle-free `BulkIoService` + precision hot-reload. However, semantic packaging, shader variant enumeration, binary `.pkg` container writing, and six-platform runtime delivery still suffer from structural splits and security/correctness bugs:

1. **Duplicate Python binary/schema logic drifts from C++**:
   - `python/pkg_archive.py` reimplements `.pkg` binary writing in Python (without cross-platform case-collision checks or custom chunk groups, using hardcoded `resource.meta`/`shader.meta` v1).
   - `python/shader_project.py` hardcodes C++ `ShaderTarget`, `ShaderPlatform`, `ShaderCodeFormat`, `ShaderVariantType`, and `MaterialPropertyValue` `std::variant` alternative indices (`{0: 6, 1: 5, 2: 7}`), parses raw `.mat` files without expanding `ScenePipelineRequests` (`SHADOWS`/`IBL`) or vertex feature combinations (`SKINNED`/`INSTANCED`), and fails on Stage 3 target-named bundles because it filters by `bundle == 'common'`.
   - `python/package_project.py` reimplements `.world` auxiliary-layer detection (missing `.payload.world`, `payloads/`, and `cells/`), catalog pruning, config staging, and preset resolution (`preset['target']` fails `test_export_preset_schema.py`).
2. **`ExportPreset` C++/Python schema drift & silent corruption**:
   - `ExportPreset.cpp` silently clears JSON boolean/numeric `cacheVariables` (such as `"SKY_BUILD_NETWORK_PLUGIN": false` in the game template) to `""` on `Load()`, ignores top-level `"defaults"`, and lacks `cookTarget`, `extraRoots`, and `chunks` rules.
3. **Six-platform runtime `BundleFS`/`UserDataFS` isolation & loose-mode read-only bug**:
   - `NativeFileSystem::IsReadOnly()` unconditionally returns `false`, so loose packaged bundles on macOS/iOS/Windows/Linux attempt to create `.bulk_gen/` inside read-only/code-signed app bundles (failing on iOS/Program Files or invalidating macOS signatures).
   - `GameApplication` maps desktop `workFs` to `GetBundlePath()` (e.g., `.app/Contents/Resources`), allows writable `workFs` to shadow packaged `configs/modules_game.json` even in Shipping, and does not gate `--project` by `SKY_DEVELOP`.
   - HarmonyOS `ohos_main.cpp` passes `{"--rhi", "vulkan"}` without `argv[0]`, causing `--rhi` to be skipped.
4. **Cross-platform Shipping compiler/tool leaks & incomplete post-package verification**:
   - `engine/aurora/shader/CMakeLists.txt` unconditionally finds `slang`/`dxcompiler` and builds `Aurora.ShaderCompiler.Static`, `ShaderCookTool`, and `ShaderHeaderTool` even in `SKY_DEVELOP=OFF` Shipping builds (leaking `dxcompiler.dll`, `dxil.dll`, and host tool binaries into desktop Shipping outputs).
   - `package_project.py` never passes explicit `-DSKY_DEVELOP=OFF` for Shipping presets (allowing stale CMake caches to leak `Aurora.ShaderCompiler` and `*.Builder` modules), HarmonyOS omits `nativeLib.filter.excludes` and `ZIP_STORED` verification on `.pkg`/`.meta`, and Android/desktop/Apple builds lack a unified Shipping leak & integrity gate.

## What Changes

1. **C++ `PackageWriter` (`SKYPGK2` v2) + Unified `package.meta` + Read-Only `NativeFileSystem`**:
   - Add shared `PackageFormat.h` (`SKYPGK2\0`, `FORMAT_VERSION = 2`, 48B header, 16B alignment, 256 MiB TOC, 4M entries, 999 volumes) and C++ `PackageWriter` in `engine/core` with symlink rejection, ASCII case-insensitive collision rejection, multi-chunk/multi-volume splitting, and atomic `package.meta` output.
   - Upgrade `PackageFileSystem` and `BundleFileSystem` to `SKYPGK2` + unified `package.meta` (supporting `base`, `shaders`, and arbitrary custom chunks, retiring `SKYPGK1` and split `resource.meta`/`shader.meta`).
   - Add `readOnly` mode to `NativeFileSystem` and construct read-only base filesystems in `PlatformBase::GetBundleFileSystem()` / `IOSPlatform::GetBundleFileSystem()` so loose packaged bundles never write `.bulk_gen/`.
2. **Fix `ExportPreset` Schema & Unify C++/Python Configuration**:
   - Update `configs/export_preset.schema.json` and `sky::ExportPreset`: retire `bundles`, add `cookTarget`, `extraRoots`, and `chunks` (`ExportPresetChunkRule`), parse boolean/numeric `cacheVariables` cleanly without corruption, support top-level `defaults`, validate `shaderTargets` unconditionally, and sort/deduplicate `shaderEnvironments[].options`.
3. **Move Shader Usage Emission, Semantic Packaging, and Deep Auditing to C++ `AssetTool`**:
   - Add `AssetTool --emit-shader-usage`: reads engine/plugin/project shader inventories plus all cooked `MaterialAssetData` products (`SPRD v3`) using real C++ `GlobalVariantLayout`, `ScenePipelineRequests`, `ShaderVariantGen`, `ShaderCompanion`, and `MaterialPropertyValue` (expanding full `SHADOWS`/`IBL`/`SKINNED`/`INSTANCED` variants for custom `.mat` files with zero hardcoded enums or variant indices).
   - Add `AssetTool pack`: computes closure from `SCAT v1` `catalog.bin` over primary `.world`s (via C++ `scene::IsAuxiliarySceneLayerPath` + `DetectWorldFileKind`) + `extraRoots`, assigns non-overlapping delivery chunks (`base`, `shaders`, custom `chunks`), runs optional `--verify-payloads` via `*.Metadata` handlers, stages clean `configs/` + `products/catalog.bin` + closure `.bin` + `products/shaders/` (retiring `bundles.json`, `asset-roots.json`, `asset-closure.json`), and writes `SKYPGK2` `.pkg` + `package.meta` via `PackageWriter`.
   - Add `AssetTool audit --package <dir> [--verify-payloads] [--shipping]`: mounts the output through real runtime `CreateBundleFileSystem`, validates `package.meta`/`.pkg`, `configs/modules_game.json`, `SCAT v1` `catalog.bin`, `SPRD v3` checksums/dependencies/payloads, shader `distribution.json` + `index.bin`, and zero Shipping contamination.
4. **Six-Platform `BundleFS`/`UserDataFS` Isolation, CMake Zero-Compiler Gating & Thin `package_project.py`**:
   - Add `Platform::GetUserDataPath()` / `GetUserDataFileSystem()` across all 6 platforms (macOS `Application Support`, Windows `%LOCALAPPDATA%` with UTF-8 `Utf16ToUtf8`, Linux `$XDG_DATA_HOME`, mobile sandbox internal dirs), isolate Shipping `GameApplication` (`--project` disabled, `configs/modules_game.json` read exclusively from read-only `bundleFs`, `workFs` bound to writable `UserDataFS`), and fix HarmonyOS `ohos_main.cpp` `argv[0]` + `WorldBuilder.cpp` `.payload.world` parity.
   - Gate `slang`, `dxcompiler`, `Aurora.ShaderCompiler.Static`, `ShaderCookTool`, `ShaderHeaderTool`, and mobile-incompatible `*.Builder` targets out of Shipping CMake configures; pass explicit `-DSKY_DEVELOP=OFF -DSKY_BUILD_TOOL=OFF -DSKY_BUILD_SANDBOX=OFF -DSKY_BUILD_TEST=OFF` for Shipping presets; add HarmonyOS `nativeLib.filter.excludes` and Android AGP 8 `packaging.jniLibs.excludes`.
   - Retire `python/pkg_archive.py` and `python/shader_project.py`; slim `python/package_project.py` into a thin platform orchestrator (`AssetTool cook` -> `AssetTool --emit-shader-usage` -> `ShaderCookTool` -> `AssetTool pack` -> `AssetTool audit` -> native IDE/CMake build -> unified 6-platform post-package gate enforcing `ZIP_STORED` on APK/HAP `.pkg`/`.meta` and zero compiler/builder/shader-source leaks).

## Impact

- Affected areas: `engine/core` (`PackageFormat`, `PackageWriter`, `PackageFileSystem`, `FileSystem`), `engine/framework` (`BundleFileSystem`, `ExportPreset`, `PlatformBase`, 6 platform backends, `GameApplication`), `engine/content` (`WorldBuilder`, `SceneLayer`), `engine/aurora/shader/CMakeLists.txt`, `tools/asset_tool` (`ShaderUsageEmitter`, `PackageCommand`, `PackageAudit`, `main`), `configs/export_preset.schema.json`, `engine/templates/` (Android/HarmonyOS/Apple/desktop templates), `python/` (retire `pkg_archive.py` & `shader_project.py`, slim `package_project.py`), and C++/Python test suites.
- Breaking changes (intentional V3 clean-slate, zero backwards-compatibility shims):
  - `SKYPGK1\0` + `resource.meta`/`shader.meta` replaced by `SKYPGK2\0` + `package.meta`.
  - `ExportPreset::bundles` and `products/bundles.json` retired in favor of `cookTarget`, `extraRoots`, `chunks`, and direct `products/catalog.bin`.
  - `python/pkg_archive.py` and `python/shader_project.py` retired in favor of C++ `AssetTool`.
  - Shipping `GameApplication` disallows `--project` and writable `workFs` shadowing of `configs/modules_game.json`.
