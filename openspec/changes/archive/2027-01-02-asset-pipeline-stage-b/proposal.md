## Why

Stage A resolved plugin-builder dependency violations and 8 concrete asset pipeline defects, but `AssetTool`, Shipping hygiene policies, and editor shader source staging still carry major architectural coupling:
- `tools/asset_tool/CMakeLists.txt` unconditionally links `Aurora.Pipeline.Static` (for a single 1-line stub `aurora::ScenePipelineRequests()`), `Aurora.Core.Static`, `Aurora.Assets.Static`, and `Content.Assets.Static` even though `AssetTool` dynamically/statically loads `Aurora.Metadata` and `Content.Metadata` from manifests.
- `tools/asset_tool/PackageCommand.cpp` hardcodes `engineDir / "plugins" / "jolt" / "LICENSE.txt"`, coupling a generic engine packager to a specific physics plugin.
- Shipping contamination blacklists are hand-duplicated across 4 independent locations (`tools/asset_tool/ToolCommon.cpp`, `tools/asset_tool/PackageAudit.cpp`, `python/package_gates.py`, and `engine/templates/game/native/CMakeLists.txt`), already drifting out of sync with `configs/modules.json` (for example, omitting `TexComp.BC` / `TexComp.ASTC`).
- `SandboxModule` stages project shaders via a 4-hop subprocess chain (`C++ SandboxModule` -> `Python package_project.py stage-shaders` -> `C++ AssetTool query` -> `Python module_resources.py`), duplicating `ProjectQuery`'s resource discovery boundary and adding an unnecessary Python runtime dependency to editor project opening.

## What Changes

- **Decouple `AssetTool` from domain static libraries**:
  - Extract pure CPU shader schema/distribution/usage/source-bundle files in `engine/aurora/core/CMakeLists.txt` into `Aurora.ShaderSchema.Static` (zero `Aurora.RHI.Static`, `Aurora.FrameBackend.Static`, or `Aurora.Pipeline.Static` dependencies), linked by both `Aurora.Core.Static` and `Aurora.Assets.Static`.
  - Introduce pure domain-agnostic cross-DLL extension registries in `Framework` (`<framework/asset/AssetToolExtensions.h>`): `IAssetToolCommand` / `AssetToolCommandRegistry` and `IPackageContributor` / `PackageContributorRegistry` (zero Shader or Scene domain types in `Framework`).
  - Own all Shader CLI/packaging extensions in `Aurora.Assets.Static` / `Aurora.Metadata` (`<aurora/adaptor/assets/AuroraAssetToolExtensions.h>`) and all Scene export/auxiliary-root extensions in `Content.Assets.Static` / `Content.Metadata` (`<content/assets/ContentAssetToolExtensions.h>`), registered/unregistered in `Init()`/`Shutdown()`.
  - Remove `Aurora.Pipeline.Static`, `Aurora.Core.Static`, `Aurora.Assets.Static`, and `Content.Assets.Static` from `tools/asset_tool/CMakeLists.txt` (linking only `Framework`), remove `tools/asset_tool/ShaderUsageEmitter.{h,cpp}`, and remove all `<aurora/...>` and `<content/...>` includes from `tools/asset_tool/`.
- **Metadata-driven plugin license staging**:
  - Add optional `"licenses": [{ "source": "...", "target": "..." }]` schema support to plugin `plugin.json` descriptors (declared in `plugins/jolt/plugin.json` for `LICENSE.txt` -> `Jolt.txt`).
  - Replace hardcoded `plugins/jolt/LICENSE.txt` in `tools/asset_tool/PackageCommand.cpp` with fail-closed deterministic discovery across `<engine>/plugins/**/plugin.json` and `<project>/plugins/**/plugin.json`.
- **Single source of truth for Shipping hygiene policy**:
  - Add `"shippingPolicy"` to `configs/modules.json` alongside module `roles`.
  - Extend `python/module_manifests.py` (`--generate` / `--check`) to derive and parity-check:
    - `engine/framework/include/framework/application/ShippingHygieneGenerated.h` (consumed by `AssetTool` `ToolCommon.cpp` and `PackageAudit.cpp`),
    - `cmake/shipping_hygiene_generated.cmake` (included by `cmake/functions.cmake` and consumed by `engine/templates/game/native/CMakeLists.txt`), and
    - runtime computation in `python/package_gates.py` (deriving `FORBIDDEN_SHIPPING_SCOPED_PATHS`, `FORBIDDEN_EXTENSIONLESS_TOOLS`, `HARMONYOS_SHIPPING_LIB_EXCLUDES`, and binary stem checks from `configs/modules.json`).
- **Pure C++ project resource discovery and shader source staging**:
  - Move `CollectProjectResourceConfigs` into `Framework` (`<framework/project/ProjectResourceDiscovery.h>`) and add `<framework/project/ShaderSourceStager.h>` (`CollectShaderSourceInventory`, `StageShaderSourceInventory`, `StageProjectShaderSources`) implementing full validation, dependency-scoped include alias checking, CRLF->LF normalization, and atomic incremental staging with stale-file retirement.
  - Reuse both in `AssetTool` (including a metadata-free `AssetTool stage-shaders` subcommand) and directly in-process in `SandboxModule::StageProjectShaderBundle`, eliminating the 4-hop Python subprocess round-trip during editor CLI startup and Hub `OpenProject`.

## Capabilities

### New Capabilities

### Modified Capabilities
- `assets`: Decoupled `AssetTool` packaging hook registries (`IShaderPackagingHook`, `IScenePackagingHook`), metadata-driven plugin `plugin.json` `licenses[]` collection, and shared C++ `ProjectResourceDiscovery` + `ShaderSourceStager`.
- `build`: `Aurora.ShaderSchema.Static` target split, `AssetTool` zero domain-static-library link boundary, and `configs/modules.json`-generated Shipping hygiene single source of truth across C++, Python, and CMake.
- `editor`: Direct in-process C++ shader source staging in `SandboxModule` replacing the 4-hop Python subprocess round-trip across CLI and Hub project opening.

## Impact

- `engine/framework/{include,src}/framework/{asset,project,application}/`: New `AssetPackagingHooks.{h,cpp}`, `ProjectResourceDiscovery.{h,cpp}`, `ShaderSourceStager.{h,cpp}`, and generated `ShippingHygieneGenerated.h`.
- `engine/aurora/{core,adaptor,runtime}/`: New `Aurora.ShaderSchema.Static` split (moving `LoadShaderResources` into `ShaderCacheService.cpp` and `BuildUsageCache` into `ShaderResolver.cpp`), `AuroraShaderPackagingHook.{h,cpp}` in `Aurora.Assets.Static`, and `Init()`/`Shutdown()` hook registration in `Aurora.Metadata`.
- `engine/content/assets/`: `ContentScenePackagingHook.{h,cpp}` and `Init()`/`Shutdown()` hook registration in `Content.Metadata`.
- `tools/asset_tool/`: Zero static domain libs, zero `<aurora/...>`/`<content/...>` includes, plugin-metadata license staging, generated Shipping hygiene consumption, and `stage-shaders` subcommand.
- `plugins/jolt/plugin.json`: Declares `"licenses"` metadata entry.
- `configs/modules.json`, `python/module_manifests.py`, `python/package_gates.py`, `cmake/functions.cmake`, `cmake/shipping_hygiene_generated.cmake`, `engine/templates/game/native/CMakeLists.txt`: Single-source Shipping hygiene generation and parity enforcement.
- `engine/sandbox/module/src/SandboxModule.cpp`: Direct in-process C++ shader staging without Python subprocesses.
