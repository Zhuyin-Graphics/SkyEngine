## 1. P0/P1 RHI, Shader & Runtime Bug Fixes

- [x] 1.1 Fix `D3D12Device::~D3D12Device()` and `MetalDevice::~MetalDevice()` to call `WaitIdle()` and reset device-owned helpers (`blitHelper`, `descriptorAllocator`) before releasing native device/allocator handles
- [x] 1.2 Fix `VulkanCommandBuffer::PipelineBarrier` and `D3D12CommandBuffer::PipelineBarrier` to verify `GetDevice() == &device` before backend `static_cast`, and fix DX12 `ib.subRange`, image UAV barriers, and no-op state skips
- [x] 1.3 Fix `VulkanGraphResources.cpp` `inputLayoutKey` 16-image bit-shift collision to cover all 32 supported image slots safely
- [x] 1.4 Stop `D3D12FrameCompiler.cpp` from fabricating `elidedStoreOps` telemetry when DX12 does not emit `RenderPassPlan` steps
- [x] 1.5 Fix multi-frame compressed texture upload verification in `FrameGraphAnalysis.cpp` (`initializedRegions` block-aligned support for compressed formats) and `ResourceUploader.cpp` (`Verify()` via `ImportImagePrefix` instead of hardcoded 4/8-byte texel division), plus unit test
- [x] 1.6 Fix `SceneRenderFeature.cpp` `ResolvePerDrawSet3Plan` to disable fast path only for truly inactive Set-3 declarations
- [x] 1.7 Fix `SceneTsaaRenderer.{h,cpp}` to include `subMesh` in `ObjectKey` and `Motion()` draw identity map, plus unit test for multi-subMesh TSAA entities
- [x] 1.8 Add thread-safe selective `Drain(RenderFeatureId, ...)` to `SceneExtensionRetirementQueue` and drain runtime retirements in `AuroraModule::Pump()` and selectively in `EditorRendererWindows.cpp`, plus unit test
- [x] 1.9 Fix `ShaderCompanion.cpp` to reject unknown top-level JSON keys and update `VegetationCull.slang.json` / `VegetationFoliage.slang.json` to valid companion entry declarations, plus unit test
- [x] 1.10 Fix `GlobalVariantLayout::Init` bit-budget double-count and `ShaderTarget::END` loop, `ShaderVariantGen.cpp` `: bool` type assignment, and `ShaderEnvironmentJson.h` enum range check before cast, plus unit tests
- [x] 1.11 Add `Vegetation.AuroraRender` to `SandboxModule.optionalDependencies` in `configs/modules_editor.json` and switch `VegetationRenderFactory::Register` to `std::shared_ptr<Impl>` across all call sites

## 2. Forbidden CMake Layering Cleanup

- [x] 2.1 Move `GlobalVariantLayout.{h,cpp}` and `ShaderVariantAssembler.{h,cpp}` into `engine/aurora/core/{include,src}/aurora/shader/`, update include paths, and remove `Aurora.Pipeline.Static` from `ShaderCookTool`
- [x] 2.2 Move pure POD scene view/post-process settings structs and validators (`SceneBloom`, `SceneGi`, `SceneTsaa`, `SceneTsaaConstants`, `ScenePostProcessSettings`, `SceneViewSettings` / `ValidateSceneExposure` / `SceneExposureLog2`) into `Aurora.Core.Static`, update `AuroraComponentData.h` and `AuroraAssetReflection.cpp`, and remove `Aurora.Pipeline.Static` from `Aurora.Assets.Static`
- [x] 2.3 Remove unused `Aurora.ShaderCompiler.Static` from `Terrain.Adaptor` and unused `Aurora.ShaderCompiler.Static` + `Aurora.Pipeline.Static` from `Vegetation.Adaptor`

## 3. Dead Code & Empty 4x Variant Bloat Removal

- [x] 3.1 Delete `SlangFileSystemAdapter.{h,cpp}` and remove unused include from `ShaderCompilerSlang.cpp`
- [x] 3.2 Extract `RgFieldType` to `ShaderFieldType.h`, remove `Get*BlockDesc()` from `SharedShader.h`, and delete `RgBlockDesc.{h,cpp}`, `ReflectionValidation.{h,cpp}`, `RgBlockDescTest.cpp`, and `ReflectionValidationTest.cpp`
- [x] 3.3 Delete `ShaderHeaderTool.cpp` and its CMake target in `engine/aurora/shader/CMakeLists.txt`
- [x] 3.4 Delete dead `IScenePrepareFeature` and unused `class PreparePlanBuilder;` forward declaration in `IRenderFeature.h`
- [x] 3.5 Remove empty `SHADOWS` and `IBL` pipeline variant keys from `pipeline_variants.slang`, `engine/aurora/resources.json`, `SceneRenderFeature.cpp` (`PipelineValues` / `ScenePipelineRequests`), and update affected tests

## 4. Verification

- [x] 4.1 Run `openspec validate refactor-aurora-core-phase0-cleanup` and `python python/tests/test_cmake_source_ownership.py`
- [x] 4.2 Verify ASCII-only compliance on all touched `.h`/`.cpp` files
- [x] 4.3 Build all affected Aurora, Sandbox, Terrain, and Vegetation targets and run full CPU (and available GPU) test suites via `ctest`
