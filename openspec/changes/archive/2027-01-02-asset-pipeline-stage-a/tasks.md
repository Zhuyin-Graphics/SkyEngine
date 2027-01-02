## 1. Blind Test Authoring (Isolated Outside Workspace During Implementation)

- [x] 1.1 Author isolated blind unit tests for `Framework` / `Aurora.Cook` / `AssetTool` (`ComputeFingerprintFor`, `AuroraImageBuilder::GetVersionForSettings`, `AssetBuilder::AppendExtraCookKeyBytes` + `CookEngine` CookKey isolation, `ForEachBundleRegularFile` on `MultiFileSystem`/`PackageFileSystem`, `ExportPresets::Load` Windows long-path round-trip, and `ShaderUsageEmitter` custom `--target` + `shader.spirv` parsing & fail-closed validation).
- [x] 1.2 Author isolated blind unit tests for `LodGroupComponent` non-blocking polling + `RenderSceneBridge` non-blocking pending preservation, `SoftBodyBuilder` `IsPlatformDependent()` + `AppendExtraCookKeyBytes()` mesh-domain DDC isolation, and `VegetationComponent` fail-safe hot-reload retention & `GetLastLoadError()`.
- [x] 1.3 Author isolated blind Python/CMake contract tests verifying `Aurora.Cook.ImageEncoder.Interface` decoupling for `TexComp.{BC,ASTC}`, `Terrain.Core.Static` decoupling `TerrainBuilder.Static` from `Terrain.Static`, `SoftBody.Assets.Static` decoupling from `SoftBody.Authoring.Static`, `SoftBody.Editor -> SoftBody.Builder` manifest dependency, and `SkyUsd.Exporter` static packaging (`SKY_STATIC_MODULE_TARGETS`).
- [x] 1.4 Ensure all blind test files remain strictly outside the workspace while the Implementer works.

## 2. Target Layering & Module Packaging Fixes

- [x] 2.1 Add header-only `Aurora.Cook.ImageEncoder.Interface` in `engine/aurora/cook/CMakeLists.txt` and switch `TexComp.BC.Static` / `TexComp.ASTC.Static` (and `TexComp.BC` / `TexComp.ASTC`) away from linking `AuroraCook.Static`.
- [x] 2.2 Split `TerrainSource`, `TerrainGenerator`, `TerrainAssetBuilder`, and `TerrainTileKey` into `Terrain.Core.Static` in `plugins/terrain/CMakeLists.txt` and switch `TerrainBuilder.Static` from `Terrain.Static` to `Terrain.Core.Static`.
- [x] 2.3 Split `SoftBodyRecipe` into `SoftBody.Recipe.Static` in `plugins/softbody/core/assets/CMakeLists.txt`, remove `SoftBody.Authoring.Static` from `SoftBody.Assets.Static`, move `RegisterSoftBodyRecipeTypes()` from `SoftBodyAssetsModule` to `SoftBodyBuilderModule`, link `SoftBody.Recipe.Static` in `SoftBody.Builder.Static` / `SoftBody.Editor.Static` / `SoftBody.AssetsTest`, add `SoftBody.Builder` to `SoftBody.Editor` dependencies in `configs/modules.json`, and regenerate manifests via `python python/module_manifests.py --generate`.
- [x] 2.4 Migrate `SkyUsd.Exporter` (`plugins/usd/exporter/CMakeLists.txt` & `module/UsdExporterModule.cpp`) to `sky_add_module` + `REGISTER_MODULE_TAGGED`.

## 3. Framework, DDC, VFS, Preset & Tool Fixes

- [x] 3.1 Add `AssetBuilder::GetVersionForSettings` and `AssetBuilder::AppendExtraCookKeyBytes` (`engine/framework/include/framework/asset/AssetBuilder.h`) and wire them into `CookEngine::Run` (`engine/framework/src/asset/CookEngine.cpp`).
- [x] 3.2 Add `ImageBlockEncoderRegistry::ComputeFingerprintFor` (`IImageBlockEncoder.h`) and override `AuroraImageBuilder::GetVersionForSettings` (`AuroraImageBuilder.{h,cpp}`).
- [x] 3.3 Override `SoftBodyBuilder::IsPlatformDependent()` and `SoftBodyBuilder::AppendExtraCookKeyBytes()` (`plugins/softbody/builder/{include,src}/SoftBodyBuilder.*`).
- [x] 3.4 Fix `sky::asset_io::ForEachBundleRegularFile` (`engine/framework/src/asset/AssetIoInternal.h`) to fall through to `fs->ListFiles()` when `GetPath()` is not an existing OS directory.
- [x] 3.5 Fix `ExportPresets::Load` (`engine/framework/src/project/ExportPreset.cpp`) to open files via `ToNativeFsPath(...)`.
- [x] 3.6 Add `ShaderUsageEmitOptions::target`, wire `--target` separately in `tools/asset_tool/main.cpp`, pass `options.target` in `ShaderUsageEmitter.cpp`, and wire strict `<major>.<minor>` `CookConfig::shader.spirv` parsing before preset overrides.

## 4. Renderer, Editor Hub & Vegetation Hot-Reload Fixes

- [x] 4.1 Add non-blocking `PollLodGroupNonBlocking` / `TryGetLodGroupAssetNonBlocking` / `GetLodGroupLoadErrorNonBlocking` on `LodGroupComponent` and update `RenderSceneBridgeActorEval.cpp` to evaluate LodGroup strictly non-blockingly.
- [x] 4.2 Add `EditorRenderer::MergeProjectShaderBundle` (`EditorRenderer.h` / `EditorRendererWindows.cpp`) and invoke `StageProjectShaderBundle` + `MergeProjectShaderBundle` in `SandboxModule::OpenProject()` (`SandboxModule.cpp`).
- [x] 4.3 Add `GetLastLoadError()`, `LOG_E` error reporting, and fail-safe retention of existing live instances on failed load or failed `ReadVegetationInstances` in `VegetationComponent` (`VegetationComponent.{h,cpp}`).

## 5. Blind Verification & Contract Audits

- [x] 5.1 Stage all isolated blind tests into the workspace, build and run all affected C++ test executables (`FrameworkTest`, `Aurora.CookTest`, `Aurora.AdaptorTest`, `TerrainPluginTest`, `SoftBody.AssetsTest`, `SoftBody.BuilderTest`, `VegetationPluginTest`, `EditorRenderTest`, `SandboxProjectTest`, plus `TexComp.BCTest`/`TexComp.ASTCTest` with plugins ON) and verify 100% green.
- [x] 5.2 Run `python python/module_manifests.py --check`, `python -m unittest python/tests/test_module_configuration.py`, `test_cmake_source_ownership.py`, `test_stage_a_asset_pipeline_blind.py`, `clang-format --dry-run -Werror`, and ASCII/rule audit on all modified/new files.
