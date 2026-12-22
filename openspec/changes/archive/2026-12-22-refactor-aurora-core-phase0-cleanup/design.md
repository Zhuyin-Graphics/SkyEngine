## Context

This change implements **Phase 0** of the Aurora Render Core reorganization (`refactor/aurora-render-core`). A full codebase audit on `origin/main` (`83ac47d0`) identified:
1. **Correctness & crash risks**: missing `WaitIdle()` and inverted teardown order in DX12/Metal devices; compressed multi-frame texture chunk upload rejection in both `FrameGraphAnalysis` and `ResourceUploader::Verify`; 16-image bit-shift overflow in `VulkanGraphResources` `inputLayoutKey`; unconditionally disabled `PerDrawSet3Plan` fast path in `SceneRenderFeature`; missing `subMesh` in `SceneTsaaRenderer` object/motion keys; missing `SceneExtensionRetirementQueue` drain in `AuroraModule::Pump()`; unchecked `static_cast` in `PipelineBarrier`; fabricated `elidedStoreOps` telemetry in `D3D12FrameCompiler`; ignored unknown keys in `ShaderCompanion` masking malformed Vegetation `.slang.json` files; `: bool` type loss in `ShaderVariantGen`, bit-budget double-count in `GlobalVariantLayout::Init`, and unchecked JSON enum casts in `ShaderEnvironmentJson.h`; cross-DLL `new`/`delete` heap mismatch in `VegetationRenderFactory`.
2. **Forbidden CMake layering dependencies**: `ShaderCookTool -> Aurora.Pipeline.Static`, `Aurora.Assets.Static -> Aurora.Pipeline.Static` (violating the existing `aurora-renderer` spec), `Terrain.Adaptor -> Aurora.ShaderCompiler.Static`, and `Vegetation.Adaptor -> {Aurora.ShaderCompiler.Static, Aurora.Pipeline.Static}`.
3. **Dead scaffolding & variant bloat**: `RgBlockDesc` / `ReflectionValidation` / `ShaderHeaderTool` / `SlangFileSystemAdapter` / `IScenePrepareFeature` have zero production callers; `SHADOWS` and `IBL` pipeline variant keys are tested by zero `.slang`/`.slangh` files yet multiply material shader cook permutations by 4x.

## Goals / Non-Goals

**Goals:**
- Fix all confirmed P0/P1 bugs and add targeted CPU unit tests covering every regression path.
- Sever all forbidden CMake layering dependencies cleanly without circular includes or duplicate reflection owners.
- Retire verified dead code and empty `SHADOWS`/`IBL` pipeline variants while keeping all existing unit and integration tests green.

**Non-Goals:**
- Introducing new rendering backends, FrameGraph execution backend (`IRenderBackend`), Slang `ShaderMetaTool`, or `RenderScene` ECS redesign (scheduled for Phases 1-5).
- Removing legacy imperative RHI classes (`CommandPool`, `GraphicsEncoder`, `ResourceGroup`, etc.) before Phase 2 backend migration.
- Refactoring `DeferredEntityCommand` / `ScenePrepareScheduler` (scheduled for Phase 3).

## Decisions

### 1. Decouple `Aurora.Assets.Static` from `Aurora.Pipeline.Static` via Core Scene Settings Headers
- **Decision**: Move pure POD scene settings structs and their pure CPU validators (`SceneBloomSettings` / `ValidateSceneBloom`, `SceneGiSettings` / `ValidateSceneGi`, `SceneTsaaSettings` / `ValidateSceneTsaa` / `SceneTsaaJitter` / `SceneTsaaProjection` + `SceneTsaaConstants.h`, `SceneGtaoSettings` / `SceneSsrSettings` / `ScenePostProcessSettings` / `ValidateScenePostProcessSettings`, and `SceneViewSettings` / `ValidateSceneExposure` / `SceneExposureLog2`) into `Aurora.Core.Static` under `engine/aurora/core/include/aurora/renderer/` and `engine/aurora/core/src/renderer/`. Retain thin forwarding includes in `engine/aurora/pipeline/include/aurora/pipeline/` (`SceneBloom.h`, `SceneGi.h`, `SceneTsaa.h`, `SceneTsaaConstants.h`, `ScenePostProcess.h`, `SceneRenderFeature.h`) so pipeline consumers keep compiling unchanged while `AuroraComponentData.h` and `AuroraAssetReflection.cpp` include `<aurora/renderer/...>` directly and `Aurora.Assets.Static` removes `Aurora.Pipeline.Static` from `LINK_LIBS`.
- **Rationale**: These types depend solely on `Core` math and `RendererTypes.h` (`Aurora.Core.Static`). Keeping them in `Aurora.Pipeline.Static` forced offline `Aurora.Metadata` / `AssetTool` to drag the entire rendering pipeline library into asset-only targets.
- **Alternatives considered**: Creating a new `Aurora.Settings.Static` library was rejected to avoid adding extra static target bloat when `Aurora.Core.Static` already owns `RendererTypes.h` and `SceneMedium.h`.

### 2. Relocate `GlobalVariantLayout` and `ShaderVariantAssembler` into `Aurora.Core.Static`
- **Decision**: Move `GlobalVariantLayout.{h,cpp}` and `ShaderVariantAssembler.{h,cpp}` from `engine/aurora/pipeline/` to `engine/aurora/core/include/aurora/shader/` and `engine/aurora/core/src/aurora/shader/`, update all in-repo `#include` paths to `<aurora/shader/...>`, and remove `Aurora.Pipeline.Static` from `ShaderCookTool`.
- **Rationale**: Both classes depend only on `Aurora.Core.Static` (`ShaderVariant.h`, `ShaderCacheStore.h`, `ShaderFileSystem.h`, `ShaderHash.h`, `ShaderVariantGen.h`) and `Aurora.RHI.Static` (`Device.h`, `Shader.h`). Offline `ShaderCookTool` has no business linking scene render passes.

### 3. Compressed Texture Multi-Frame Upload Verification via Shared Prefix Resolution
- **Decision**: In `FrameGraphAnalysis.cpp`, allow `CompressedSampledFormat(desc.format)` for `initializedRegions` while enforcing the same block-alignment rules already enforced by `BufferImageCopyPass`. In `ResourceUploader::State::Verify()`, verify `ResolveInitializedImageContents(target)` against `ResolveInitializedImageContents(ImportImagePrefix(backing, item.first, target.initial))` instead of hardcoded `texelBytes = 4 or 8`.
- **Rationale**: `ImportImagePrefix` already calculates exact layer/mip/row/block-tail initialization regions using `GetImageFormatInfo`. Reusing it as the single source of truth eliminates format-specific divergence across RGBA8, RGBA16F, R8, BC5, BC7, and ASTC.

### 4. Retire `RgBlockDesc` While Preserving `RgFieldType` in `ShaderFieldType.h`
- **Decision**: Extract `enum class RgFieldType` into `engine/aurora/core/include/aurora/shader/ShaderFieldType.h` (included by `Material.h`, `ShaderUniform.h`, `SharedShaderTypes.h`), then delete `RgBlockDesc.{h,cpp}`, `Get*BlockDesc()`, `ReflectionValidation.{h,cpp}`, and their tests.
- **Rationale**: `SharedShader` already validates CPU-to-GPU uniform layouts via `ShaderCpuSchema` and `UniformUploadPlan` directly against compiled shader reflection; `RgBlockDesc` is completely redundant dead weight. Keeping `RgFieldType` temporarily avoids unnecessary churn across `Material` asset serialization until Phase 1 unifies `ShaderValueType`.

### 5. Selective Per-Scene `SceneExtensionRetirementQueue::Drain`
- **Decision**: Add a thread-safe `Drain(RenderFeatureId scene, std::vector<SceneExtensionRetirement> &out)` overload (protected by `std::mutex`) that removes only entries matching `scene` (preserving entries destined for other hosts/scenes such as editor preview vs runtime), and call it from both `AuroraModule::Pump()` and `EditorRendererWindows.cpp`. Keep the parameterless `Drain(out)` for tests/cleanup.
- **Rationale**: Previously, `EditorRendererWindows.cpp` drained and discarded retirements belonging to other scenes, while `AuroraModule::Pump()` never drained at all, leaking GPU resources of unloaded scene extensions in runtime builds.

### 6. Cross-DLL Safe `VegetationRenderFactory::Register`
- **Decision**: Change `VegetationRenderFactory::Register(std::shared_ptr<Impl> impl)` (storing `std::shared_ptr<Impl>` instead of `std::unique_ptr<Impl>`).
- **Rationale**: `VegetationRenderFactory` is a process-wide `Singleton` instantiated across DLL boundaries (`Vegetation.AuroraRender.dll` registers an `Impl` allocated on its heap; `UnRegister()` or singleton teardown may execute in another DLL). `std::shared_ptr` type-erases the deleter inside the allocating DLL, avoiding Windows CRT cross-DLL heap corruption.

### 7. Remove Empty `SHADOWS` and `IBL` Pipeline Variant Keys
- **Decision**: Remove `SHADOWS` and `IBL` from `pipeline_variants.slang`, `engine/aurora/resources.json`, `SceneRenderFeature::PipelineValues()`, and `ScenePipelineRequests()`. Retain `AURORA_TILE_LOCAL_READ` and `AURORA_TILE_DEPTH_LOCAL_READ` in `pipeline_variants.slang`.
- **Rationale**: Dynamic shadows and IBL are controlled at runtime via uniform parameters (`shadowControl.x`, `environmentIntensity`), and zero `.slang`/`.slangh` files reference `#if SHADOWS` or `#if IBL`. Removing them reduces scene material shader variants from 12 to 3 (default / `SKINNED` / `INSTANCED`) with zero rendering behavior change.

## Risks / Trade-offs

- **[Risk] Removing `SHADOWS`/`IBL` affects tests checking synthetic or production `pipeline_variants.slang`** -> **Mitigation**: Keep tests that test generic pipeline variant mechanics using synthetic schemas (`GlobalVariantLayoutTest`, `ShaderVariantAssemblerTest`, `ShaderVariantTest`, `MaterialAssetTest`, `RendererCpuTest`) intact, and update tests reading production `pipeline_variants.slang` or `ScenePipelineRequests` (`SceneViewSettingsTest`, `SkeletalSceneAssetTest`) to assert the updated clean contract.
- **[Risk] Changing `VegetationRenderFactory::Register` signature breaks out-of-tree callers** -> **Mitigation**: Update all 4 in-repo call sites (`VegetationRenderModule.cpp`, `VegetationNativeDemoTest.cpp`, `VegetationCellCullTest.cpp`, `VegetationRenderAdaptorTest.cpp`) in the same commit; no external ABI stability promise exists for internal engine seams.
- **[Risk] Moving `SceneSettings` headers changes `CMake` source lists** -> **Mitigation**: Run `python python/tests/test_cmake_source_ownership.py` and rebuild all Aurora, Sandbox, Terrain, and Vegetation targets to verify zero duplicate source ownership and zero missing includes.
