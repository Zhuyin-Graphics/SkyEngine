## Context

Stage A is the first of four planned Asset Pipeline hardening phases following PR #150 (`aurora-rhi-dedup`), PR #151 (`texcomp-plugins-drop-ispc`), and PR #152 (`asset-v3-pipeline-cleanup`). It focuses on zero-risk target-layering corrections and eight verified functional defects without broad file relocations or breaking existing public APIs.

## Goals / Non-Goals

**Goals:**
- Break transitive dependency bloat in `TexComp.BC` / `TexComp.ASTC` (`Aurora.Cook.ImageEncoder.Interface`), `TerrainBuilder.Static` (`Terrain.Core.Static`), and Shipping `SoftBody.Assets` (`SoftBody.Recipe.Static` + single reflection owner `SoftBody.Builder`).
- Standardize `SkyUsd.Exporter` onto `sky_add_module` + `REGISTER_MODULE_TAGGED`.
- Make DDC CookKeys accurate for per-format image encoders (`ComputeFingerprintFor` + `GetVersionForSettings`) and target/mesh-domain-dependent `SoftBodyBuilder` (`AppendExtraCookKeyBytes` + `IsPlatformDependent`).
- Fix non-blocking `LodGroupComponent` evaluation in `RenderSceneBridge`, `ForEachBundleRegularFile` VFS fallback, `ShaderUsageEmitter` `--target` + `CookConfig::shader.spirv` wiring, Hub-open shader bundle merging in `EditorRenderer`/`SandboxModule`, Windows long-path `ExportPresets::Load`, and fail-safe `VegetationComponent` hot-reload retention.

**Non-Goals:**
- Decoupling `AssetTool` from Aurora/Content static libs (deferred to Stage B).
- Splitting `Framework` into Runtime vs `Framework.AssetCook` (deferred to Stage C).
- Consolidating `Core` VFS/transaction primitives or splitting `AuroraCook.Static` sub-libraries beyond `Aurora.Cook.ImageEncoder.Interface` (deferred to Stage D).
- Moving or renaming existing source files on disk (`AGENTS.md` separates functional fixes from directory reorganization).

## Decisions

1. **Header-only `Aurora.Cook.ImageEncoder.Interface` + settings-scoped DDC fingerprinting**:
   - Define `INTERFACE` target `Aurora.Cook.ImageEncoder.Interface` in `engine/aurora/cook/CMakeLists.txt` exposing `${CMAKE_CURRENT_SOURCE_DIR}/image/include` and linking only `Core`. `AuroraCook.Static` links it publicly; `TexComp.BC.Static` and `TexComp.ASTC.Static` link only `Aurora.Cook.ImageEncoder.Interface`, `Core`, and their codec library (`3rdParty::bc7enc_rdo` / `3rdParty::astc`), while their module targets (`TexComp.BC` / `TexComp.ASTC`) link `TexComp.*.Static` + `Framework`.
   - Keep `ImageBlockEncoderRegistry::ComputeFingerprint(uint32_t)` intact for callers/tests, and add `ComputeFingerprintFor(ImageEncode encode, uint32_t baseVersion) const`: returns `baseVersion` for `NONE`, invalid enum values, or unregistered slots; otherwise deterministically hashes `(baseVersion, encode, encoderId, encoderVersion)` (guaranteed non-zero).
   - Add `virtual uint32_t AssetBuilder::GetVersionForSettings(const Any &resolvedSettings) const` (defaulting to `GetVersion()`) and `virtual bool AssetBuilder::AppendExtraCookKeyBytes(const CookConfig &config, const std::string &target, const Any &resolvedSettings, std::vector<uint8_t> &out) const` (defaulting to `true`). `CookEngine` invokes both when populating `CookKeyInput`.
   - `AuroraImageBuilder` overrides `GetVersionForSettings` to delegate to `ComputeFingerprintFor(cfg->encode, 2u)` when `resolvedSettings` holds `ImageCookSettings`.
   - `SoftBodyBuilder` overrides `IsPlatformDependent() { return true; }` and `AppendExtraCookKeyBytes(...)` to query `config.ResolveMergedDomainJson(target, "mesh", mergedMeshJson, &err)` and append `"mesh:"` + `mergedMeshJson` (zero `AuroraCook.Static` linkage required).

2. **Target splits in `plugins/terrain` and `plugins/softbody` without directory churn**:
   - `plugins/terrain/CMakeLists.txt`: compile `TerrainSource.cpp`, `TerrainGenerator.cpp`, `TerrainAssetBuilder.cpp` (and headers `TerrainSource.h`, `TerrainGenerator.h`, `TerrainAssetBuilder.h`, `TerrainTileKey.h`) in a new `Terrain.Core.Static` (`PUBLIC_INC runtime/include`, `LINK_LIBS Terrain Terrain.Assets.Static Framework Core`, `PIC ON`). Remove those three `.cpp` files from `Terrain.Static` (maintaining single compilation owner) and link `Terrain.Core.Static` into both `Terrain.Static` and `TerrainBuilder.Static`, removing `Terrain.Static` from `TerrainBuilder.Static`.
   - `plugins/softbody/core/assets/CMakeLists.txt`: `SoftBody.Assets.Static` compiles strictly `SoftBodyAsset.{h,cpp}` and `SoftBodyComponentData.h` (`LINK_LIBS Physics.SoftBody.Interface Framework`). Create `SoftBody.Recipe.Static` (gated by `SKY_DEVELOP OR SKY_BUILD_TEST OR SKY_BUILD_SANDBOX`) compiling `SoftBodyRecipe.{h,cpp}` (`PUBLIC_INC include`, `LINK_LIBS SoftBody.Assets.Static SoftBody.Authoring.Static Framework`). Remove `RegisterSoftBodyRecipeTypes()` from `SoftBodyAssetsModule::RegisterMeta()` and place it in `SoftBodyBuilderModule::RegisterMeta()`. Add `"SoftBody.Builder"` to `SoftBody.Editor`'s `dependencies` in `configs/modules.json` (and regenerate manifests) so `SoftBody.Builder` is the sole process-wide reflection owner in both `AssetTool` and `SandboxEditor`.

3. **Non-blocking `LodGroupComponent` evaluation in `RenderSceneBridge`**:
   - Retain existing synchronous `GetLodGroupAsset()` / `IsLodGroupLoaded()` / `HasLodGroupFailed()` / `GetLodGroupLoadError()` on `LodGroupComponent` for direct callers and existing tests.
   - Add non-blocking `PollLodGroupNonBlocking(std::string *outError = nullptr) const`, `TryGetLodGroupAssetNonBlocking() const`, and `GetLodGroupLoadErrorNonBlocking() const` that never call `SyncLodGroupBlocking()` or `BlockUntilLoaded()`.
   - Update `RenderSceneBridgeActorEval.cpp` to use strictly these non-blocking methods so `Preparing` preserves prior entities via `PreservePendingComponent(...)` and `Failed` records an issue immediately without stalling the render thread.

4. **Remaining targeted fixes**:
   - `AssetIoInternal.h` `ForEachBundleRegularFile`: only iterate `std::filesystem::recursive_directory_iterator` when `!rootStr.empty()` AND `std::filesystem::is_directory(root, ec) && !ec`; otherwise fall through to `fs->ListFiles(files)`.
   - `ExportPresets::Load`: open `std::ifstream` via `ToNativeFsPath(std::filesystem::path(path))` (symmetric with `Save()`).
   - `ShaderUsageEmitOptions` + `ShaderUsageEmitter.cpp` + `tools/asset_tool/main.cpp`: separate `options.target` (`--target`) from `options.platform` (`--platform`), pass `options.target` to `ResolveEffectiveTargetAndShaders`, and parse `resolved.spirv` (`<major>.<minor>` ASCII digits -> `profile = "spirv_<major>_<minor>"`, `minimumVersion = major * 10000 + minor * 100`, failing closed on malformed values) before applying preset `shaderEnvironments` overrides.
   - `EditorRenderer::MergeProjectShaderBundle(const FileSystemPtr &shaderBundle, std::string &error)` + `SandboxModule::OpenProject`: validate `shaderBundle` and `assets/shaders`, merge bundles transactionally into the shared `shaderResources.sources` (`ShaderFileSystem::LoadBundles`), and invoke `StageProjectShaderBundle` + `MergeProjectShaderBundle` in `SandboxModule::OpenProject()` when `!project.resourceModules.empty()`.
   - `VegetationComponent`: capture `AsyncAssetSlot` errors (`lastLoadError`, exposed via `GetLastLoadError()`), log `LOG_E`, and when `instanceCount > 0` and `ReadVegetationInstances()` fails while `loaded->Data().instances.empty()`, log `LOG_E`, record `lastLoadError`, and return without mutating `VegetationSystem`.
   - `plugins/usd/exporter`: replace `sky_add_library(TARGET SkyUsd.Exporter SHARED ...)` + `REGISTER_MODULE` with `sky_add_module(TARGET SkyUsd.Exporter ...)` + `REGISTER_MODULE_TAGGED(sky::usd::UsdExporterModule)`.

## Risks / Trade-offs

- **Risk**: `SoftBody.AssetsTest` compiles `SoftBodyRecipeTest.cpp` alongside `SoftBodyAssetTest.cpp` — keep `SoftBody.AssetsTest` linking `SoftBody.Recipe.Static` under `SKY_BUILD_TEST` while enforcing via Python CMake contract tests that `SoftBody.Assets` / `SoftBody.Assets.Static` never link `SoftBody.Authoring.Static`.
- **Risk**: `AssetTool --emit-shader-usage --platform windows` (without `--target`) must continue working cleanly — `tools/asset_tool/main.cpp` only populates `shaderUsageOptions.target` when `--target` was explicitly specified, leaving `shaderUsageOptions.platform` populated from `--platform`.
- **Risk**: `EditorRenderer::MergeProjectShaderBundle` must not mutate `shaderResources.sources` if staging or bundle merge fails — `ShaderFileSystem::LoadBundles` is already transactional and leaves existing engine bundles intact on error.
