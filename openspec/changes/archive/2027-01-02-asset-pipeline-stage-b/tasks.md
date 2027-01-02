## 1. Pure CPU Shader Schema Split & Packaging Hook Contracts

- [x] 1.1 Extract `Aurora.ShaderSchema.Static` in `engine/aurora/core/CMakeLists.txt` (`Core`, `Aurora.ResourceData.Static`, `Aurora.RHI.Data.Static`, `3rdParty::rapidjson` only), moving `LoadShaderResources` into `ShaderCacheService.cpp` and `BuildUsageCache` into `ShaderResolver.cpp`, and link it from `Aurora.Core.Static` and `Aurora.Assets.Static`
- [x] 1.2 Replace `AssetPackagingHooks.{h,cpp}` with pure domain-agnostic `engine/framework/include/framework/asset/AssetToolExtensions.h` and `engine/framework/src/asset/AssetToolExtensions.cpp` defining `IAssetToolCommand` / `AssetToolCommandRegistry` and `IPackageContributor` / `PackageContributorRegistry` (`Singleton<T>`, fail-closed duplicate/null/empty checks, lock-free shared_ptr release on unregister, zero shader/scene types in `Framework`)
- [x] 1.3 Replace `AuroraShaderPackagingHook.{h,cpp}` with `AuroraAssetToolExtensions.{h,cpp}` in `Aurora.Assets.Static` (`CreateAuroraShaderUsageCommand()` + `CreateAuroraPackageContributor()`, zero `Aurora.Pipeline.Static` dependency) and wire `Init()`/`Shutdown()` registration with partial-failure rollback in `engine/aurora/runtime/src/AuroraMetadata.cpp`
- [x] 1.4 Replace `ContentScenePackagingHook.{h,cpp}` with `ContentAssetToolExtensions.{h,cpp}` in `Content.Assets.Static` (`CreateContentSceneExportCommand()` + `CreateContentPackageContributor()`) and wire `Init()`/`Shutdown()` registration with partial-failure rollback in `engine/content/assets/module/ContentMetadata.cpp`

## 2. Single Source of Truth for Shipping Hygiene Rules

- [x] 2.1 Add `"shippingPolicy"` to `configs/modules.json` and extend `python/module_manifests.py` to compute Shipping hygiene rules, generate and parity-check `engine/framework/include/framework/application/ShippingHygieneGenerated.h` and `cmake/shipping_hygiene_generated.cmake`
- [x] 2.2 Run `python/module_manifests.py --generate` and `--check` to emit and verify all generated manifests, C++ header, and CMake fragment
- [x] 2.3 Update `python/package_gates.py` to derive `FORBIDDEN_SHIPPING_SCOPED_PATHS`, `FORBIDDEN_EXTENSIONLESS_TOOLS`, `HARMONYOS_SHIPPING_LIB_EXCLUDES`, and `_is_forbidden_binary_stem` from `configs/modules.json` via `module_manifests.compute_shipping_hygiene()`
- [x] 2.4 Include `shipping_hygiene_generated.cmake` in `cmake/functions.cmake` and replace hardcoded Shipping filter regexes/3rd-party exclusions in `engine/templates/game/native/CMakeLists.txt` with `SKY_SHIPPING_FORBIDDEN_MODULE_REGEX` and `SKY_SHIPPING_FORBIDDEN_3RD_TARGETS`

## 3. Shared C++ Project Resource Discovery & Shader Source Stager

- [x] 3.1 Move `CollectProjectResourceConfigs` into `engine/framework/include/framework/project/ProjectResourceDiscovery.h` / `engine/framework/src/project/ProjectResourceDiscovery.cpp`
- [x] 3.2 Implement `engine/framework/include/framework/project/ShaderSourceStager.h` / `engine/framework/src/project/ShaderSourceStager.cpp` (`CollectShaderSourceInventory`, `StageShaderSourceInventory`, `StageProjectShaderSources`) with full validation, export/orphan checks, dependency-scoped alias collision checks, LF normalization, and atomic incremental staging
- [x] 3.3 Update `engine/sandbox/module/src/SandboxModule.cpp` (`StageProjectShaderBundle`) to invoke `sky::StageProjectShaderSources` directly in-process without spawning Python or `AssetTool` subprocesses

## 4. Decouple `AssetTool` & Metadata-Driven Plugin Licenses

- [x] 4.1 Remove `Content.Assets.Static`, `Aurora.Assets.Static`, `Aurora.Pipeline.Static`, and `Aurora.Core.Static` from `tools/asset_tool/CMakeLists.txt` (linking only `Framework`) and eliminate all `<aurora/...>` and `<content/...>` includes under `tools/asset_tool/`
- [x] 4.2 Delete `tools/asset_tool/ShaderUsageEmitter.{h,cpp}`, move `ResolveEffectiveTargetAndShaders` / `LoadProjectAndPreset` into `ProjectResourceDiscovery.{h,cpp}`, refactor `tools/asset_tool/{ToolCommon,ProjectQuery,PackageCommand,PackageAudit,main}.*` to dispatch generically through `AssetToolCommandRegistry` and `PackageContributorRegistry` (zero hardcoded shader-usage or scene-export domain handlers), and update `python/tests/test_android_runtime_manifest.py` to include `cmake/shipping_hygiene_generated.cmake` alongside its sliced template helper
- [x] 4.3 Add `"licenses"` metadata to `plugins/jolt/plugin.json`, replace hardcoded `plugins/jolt/LICENSE.txt` in `tools/asset_tool/PackageCommand.cpp` with fail-closed `plugin.json` license discovery, and update `python/tests/test_platform_package_configs.py::test_jolt_notice_is_staged_with_runtime_configs`

## 5. Blind TDD Verification & Contract Audits

- [x] 5.1 Execute blind C++ unit tests in Debug mode (`FrameworkTest`, `Aurora.CoreTest`, `Aurora.AdaptorTest`, `Aurora.Renderer.ModuleCpuTest`, `Content.AssetsTest`, `EditorRenderTest`, `SandboxProjectTest`) covering hooks, `ShaderSourceStager`, `ProjectResourceDiscovery`, `ShippingHygieneGenerated`, and `SandboxModule` in-process staging
- [x] 5.2 Execute blind Python contract & end-to-end packaging tests (`test_stage_b_asset_pipeline_blind.py`, `test_module_configuration.py`, `test_cmake_source_ownership.py`, `test_module_resources.py`, `test_shader_project.py`, `test_platform_package_configs.py`, `test_runtime_resource_staging.py`, `test_develop_configuration.py`, `test_pkg_packaging.py`, `test_v3_hardening_blind.py`, `test_v3_round2_packaging_blind.py`) against freshly built Debug `AssetTool`
