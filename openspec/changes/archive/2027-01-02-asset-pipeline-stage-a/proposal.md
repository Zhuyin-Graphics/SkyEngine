## Why

A holistic post-V3 review of SkyEngine's Asset Pipeline on `main` (`62fcdf04`) uncovered three immediate target-layering violations (causing heavy transitive dependency bloat and shipping offline generators) alongside eight verified functional bugs in hot-reload, DDC keying, VFS traversal, shader usage emission, Hub shader staging, long-path loading, and static module packaging. Fixing these targeted structural boundaries and defects in Stage A establishes a clean, reliable baseline before subsequent `AssetTool` decoupling (Stage B) and `Framework` Runtime/Cook splitting (Stage C).

## What Changes

- **Header-only image encoder contract & per-format DDC fingerprinting**:
  - Extract a header-only `Aurora.Cook.ImageEncoder.Interface` target (`ImageTypes.h`, `ImageBuildConfig.h`, `IImageBlockEncoder.h`, linking only `Core`) so `TexComp.BC` and `TexComp.ASTC` stop linking `AuroraCook.Static` (`assimp`/`meshoptimizer`/`stb`/`Animation.*`/`Physics.SoftBody.Interface`).
  - Add `ImageBlockEncoderRegistry::ComputeFingerprintFor(ImageEncode, uint32_t)` and `AssetBuilder::GetVersionForSettings(const Any &)` so `AuroraImageBuilder` scopes its DDC fingerprint strictly to the active `ImageEncode` format rather than invalidating unrelated formats when another encoder plugin is loaded.
- **Resolve plugin target layering violations (`AGENTS.md` compliance)**:
  - Split `TerrainSource`, `TerrainGenerator`, `TerrainAssetBuilder`, and `TerrainTileKey` into runtime-free `Terrain.Core.Static` so `TerrainBuilder.Static` no longer links runtime `Terrain.Static`.
  - Split `SoftBodyRecipe` into develop/editor/test-gated `SoftBody.Recipe.Static` so Shipping `SoftBody.Assets` no longer links offline `SoftBody.Authoring.Static`; transfer sole `RegisterSoftBodyRecipeTypes()` ownership to `SoftBody.Builder` and add `SoftBody.Builder` to `SoftBody.Editor` dependencies in `configs/modules.json`.
  - Standardize `SkyUsd.Exporter` onto `sky_add_module` + `REGISTER_MODULE_TAGGED` so static module packaging covers it consistently.
- **Fix eight verified Asset Pipeline bugs**:
  - **DDC keying (`SoftBodyBuilder`)**: Add `AssetBuilder::AppendExtraCookKeyBytes(...)` (consumed by `CookEngine`) and override `IsPlatformDependent()` + `AppendExtraCookKeyBytes()` in `SoftBodyBuilder` to fold the target's merged `"mesh"` cook domain into the DDC CookKey.
  - **Non-blocking `LodGroupComponent` evaluation**: Expose non-blocking polling accessors on `LodGroupComponent` and update `RenderSceneBridge` actor evaluation so it never calls `SyncLodGroupBlocking()` / `BlockUntilLoaded()` on the render thread and properly preserves prior entities during async reloads.
  - **Virtual bundle traversal (`ForEachBundleRegularFile`)**: Fall through to `IFileSystem::ListFiles()` whenever `GetPath()` is not an existing OS directory (fixing synthetic paths on `PackageFileSystem`/`MultiFileSystem`).
  - **Shader usage target & SPIR-V resolution (`ShaderUsageEmitter`)**: Add `ShaderUsageEmitOptions::target`, pass `--target` separately from `--platform`, and wire `CookConfig::shader.spirv` into default `ShaderTargetEnvironment` (overridable by preset `shaderEnvironments`).
  - **Hub project shader parity (`EditorRenderer` / `SandboxModule`)**: Add `EditorRenderer::MergeProjectShaderBundle(...)` and invoke project shader staging in `SandboxModule::OpenProject()` so projects with `resourceModules` receive their shaders when opened via Hub as well as CLI.
  - **Long-path preset loading (`ExportPresets::Load`)**: Open preset files through `ToNativeFsPath(...)` on Windows.
  - **Fail-safe vegetation hot-reload (`VegetationComponent`)**: Log load/bulk-read errors and preserve existing live vegetation instances when `ReadVegetationInstances()` fails on a non-empty asset instead of silently wiping them.

## Capabilities

### New Capabilities

### Modified Capabilities
- `assets`: Settings-scoped builder versioning (`GetVersionForSettings`), extra cook-key input hook (`AppendExtraCookKeyBytes`), per-format `ImageBlockEncoderRegistry::ComputeFingerprintFor`, `SoftBodyBuilder` target+mesh-domain DDC coherence, `ForEachBundleRegularFile` VFS fallback, `ExportPresets::Load` Windows long-path support, and `ShaderUsageEmitter` `--target` + `CookConfig::shader.spirv` wiring.
- `build`: `Aurora.Cook.ImageEncoder.Interface` decoupling for `TexComp.{BC,ASTC}`, `Terrain.Core.Static` decoupling `TerrainBuilder.Static` from runtime `Terrain.Static`, `SoftBody.Recipe.Static` decoupling Shipping `SoftBody.Assets` from `SoftBody.Authoring.Static` with `SoftBody.Builder` as sole recipe reflection owner, and `SkyUsd.Exporter` `sky_add_module` + `REGISTER_MODULE_TAGGED` migration.
- `aurora-renderer`: Non-blocking `LodGroupComponent` polling contract in `RenderSceneBridge` actor evaluation and `EditorRenderer::MergeProjectShaderBundle` Hub-open parity in `SandboxModule`.
- `vegetation`: Fail-safe `VegetationComponent` hot-reload retention and error reporting when bulk instance decoding fails or asset resolution fails.

## Impact

- `engine/framework/{include,src}/framework/asset/` (`AssetBuilder.h`, `CookEngine.cpp`, `AssetIoInternal.h`) and `engine/framework/src/project/ExportPreset.cpp`
- `engine/aurora/cook/` (`CMakeLists.txt`, `IImageBlockEncoder.h`, `AuroraImageBuilder.{h,cpp}`) and `plugins/texcomp/{bc,astc}/CMakeLists.txt`
- `engine/aurora/adaptor/` (`LodGroupComponent.h`, `RenderSceneBridgeActorEval.cpp`)
- `engine/sandbox/{render,module}/` (`EditorRenderer.h`, `EditorRendererWindows.cpp`, `SandboxModule.cpp`)
- `tools/asset_tool/` (`ShaderUsageEmitter.{h,cpp}`, `main.cpp`)
- `plugins/terrain/` (`CMakeLists.txt`, `builder/CMakeLists.txt`)
- `plugins/softbody/` (`core/assets/CMakeLists.txt`, `core/assets/module/SoftBodyAssetsModule.cpp`, `builder/{CMakeLists.txt,include,src,module}`, `editor/CMakeLists.txt`)
- `plugins/vegetation/runtime/` (`VegetationComponent.{h,cpp}`)
- `plugins/usd/exporter/` (`CMakeLists.txt`, `module/UsdExporterModule.cpp`)
- `configs/modules.json` + regenerated host manifests + Python contract tests
