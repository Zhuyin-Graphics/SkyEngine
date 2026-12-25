## Why

Multiple rapid feature iterations across `engine/aurora` and its plugin adaptors left behind verified P0/P1 defects, three forbidden CMake layering dependencies, dead pre-refactor scaffolding (`RgBlockDesc`, `SlangFileSystemAdapter`, `ShaderHeaderTool`, `IScenePrepareFeature`), and empty 4x shader variant bloat (`SHADOWS` / `IBL` pipeline keys that zero `.slang` shaders test). Before reorganizing Aurora's core rendering architecture in subsequent phases, we must stop the bleeding, restore clean module boundaries, eliminate dead code and wasted shader permutations, and fix every confirmed correctness and teardown defect on a clean, CI-green baseline.

## What Changes

- **Device teardown, barrier validation & telemetry correctness (`aurora-rhi`)**:
  - Call `WaitIdle()` and explicitly release `blitHelper` / `descriptorAllocator` before releasing native `ID3D12Device` / `D3D12MA::Allocator` / `MTLDevice` in `D3D12Device::~D3D12Device()` and `MetalDevice::~MetalDevice()`.
  - Enforce `GetDevice() == &device` ownership checks in `VulkanCommandBuffer::PipelineBarrier` and `D3D12CommandBuffer::PipelineBarrier`, honor `ib.subRange` + image UAV barriers + no-op state skips in DX12, and fix `VulkanGraphResources` `inputLayoutKey` 16-image bit-shift collision across the full 32-image binding limit.
  - Stop `D3D12FrameCompiler` from fabricating `elidedStoreOps` telemetry when DX12 does not emit merged `RenderPassPlan` steps.
  - Allow block-aligned `initializedRegions` on compressed 2D sampled formats in `ResolveInitializedImageContents` (`FrameGraphAnalysis.cpp`) so multi-frame chunked uploads work consistently for BC5/BC7/ASTC images.
  - Fix `ShaderEnvironmentJson.h` to validate untrusted JSON enum integers against exclusive `END` sentinels before casting, fix `ShaderVariantGen.cpp` `: bool` type assignment, fix `GlobalVariantLayout::Init` bit-budget double-counting and `ShaderTarget::END` loop bound, and make `ParseShaderCompanion` reject unknown top-level JSON keys.
- **Renderer runtime bug fixes, dead code removal & 4x variant bloat cleanup (`aurora-renderer`)**:
  - Fix `ResourceUploader::State::Verify()` compressed texture chunk verification by comparing against `ResolveInitializedImageContents(ImportImagePrefix(...))` instead of hardcoded 4/8-byte texel division.
  - Fix `SceneRenderFeature::ResolvePerDrawSet3Plan` so active set-3 declarations do not unconditionally disable the per-draw set-3 fast path.
  - Fix `SceneTsaaRenderer` multi-subMesh entity tracking by including `subMesh` in both `ObjectKey` and `Motion()` draw-identity maps.
  - Add selective per-scene `Drain(RenderFeatureId, ...)` to `SceneExtensionRetirementQueue` and drain runtime retirements in `AuroraModule::Pump()` (and selectively in `EditorRendererWindows.cpp`) so unloaded scene extensions do not leak GPU resources or steal sibling scene retirements.
  - Retire `RgBlockDesc` (`RgBlockDesc.{h,cpp}`, `Get*BlockDesc()`, `ReflectionValidation.{h,cpp}` + tests, extracting pure `RgFieldType` into `ShaderFieldType.h`), `SlangFileSystemAdapter.{h,cpp}`, `ShaderHeaderTool`, and dead `IScenePrepareFeature` / `PreparePlanBuilder`.
  - Remove empty `SHADOWS` and `IBL` pipeline variant keys from `pipeline_variants.slang`, `engine/aurora/resources.json`, and `SceneRenderFeature` (`PipelineValues` / `ScenePipelineRequests`), cutting material shader permutations by 4x.
- **Strict CMake layering cleanup (`aurora-renderer`, `aurora-rhi`, `vegetation`)**:
  - Move `GlobalVariantLayout.{h,cpp}` and `ShaderVariantAssembler.{h,cpp}` from `Aurora.Pipeline.Static` into `Aurora.Core.Static` (`aurora/shader/`) and sever `ShaderCookTool -> Aurora.Pipeline.Static`.
  - Move pure POD scene view/post-process settings structs and validators (`SceneBloom`, `SceneGi`, `SceneTsaa`, `ScenePostProcessSettings`, `SceneViewSettings`, `ValidateSceneExposure`) into `Aurora.Core.Static` (`aurora/renderer/`) and sever `Aurora.Assets.Static -> Aurora.Pipeline.Static`.
  - Remove unused `Aurora.ShaderCompiler.Static` from `Terrain.Adaptor` and remove unused `Aurora.ShaderCompiler.Static` + `Aurora.Pipeline.Static` from `Vegetation.Adaptor`.
- **Vegetation editor registration & cross-DLL factory heap safety (`vegetation`)**:
  - Add `"Vegetation.AuroraRender"` to `SandboxModule.optionalDependencies` in `configs/modules_editor.json`.
  - Change `VegetationRenderFactory::Register` from raw `Impl*` ownership to `std::shared_ptr<Impl>` so destruction runs with the allocating DLL's deleter across module boundaries.
  - Fix `VegetationCull.slang.json` and `VegetationFoliage.slang.json` from invalid `{"schema": 2, "options": []}` payloads to valid companion entry lists.

## Capabilities

### New Capabilities
<!-- None; all changes extend or fix existing canonical domain specifications. -->

### Modified Capabilities
- `aurora-rhi`: Safe DX12/Metal device teardown, checked command-buffer barrier device ownership, 32-image Vulkan input-attachment layout key, compressed partial-image initialization analysis, accurate DX12 telemetry, strict shader companion / variant / JSON enum validation, and `RgBlockDesc` / `ShaderHeaderTool` / `SlangFileSystemAdapter` retirement.
- `aurora-renderer`: Compressed texture chunk upload verification, working Set-3 fast path, multi-subMesh TSAA identity, selective runtime scene-extension retirement draining, pure core ownership of scene settings and global variant layout (zero `Aurora.Assets.Static -> Aurora.Pipeline.Static` or `ShaderCookTool -> Aurora.Pipeline.Static` coupling), dead interface cleanup, and removal of empty `SHADOWS`/`IBL` pipeline variants.
- `vegetation`: Cross-DLL safe `std::shared_ptr<Impl>` factory registration, `SandboxModule` optional editor dependency on `Vegetation.AuroraRender`, valid vegetation shader companion files, and removal of forbidden `Aurora.ShaderCompiler.Static`/`Aurora.Pipeline.Static` link dependencies from `Vegetation.Adaptor`.

## Impact

- **Affected C++ / CMake / JSON targets**: `Aurora.RHI.Interface`, `Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal`, `Aurora.Core.Static`, `Aurora.ShaderCompiler.Static`, `ShaderCookTool`, `Aurora.Pipeline.Static`, `Aurora.Assets.Static`, `Aurora.Adaptor.Static`, `Sandbox.Render`, `Terrain.Adaptor`, `Vegetation`, `Vegetation.Adaptor`, `Vegetation.AuroraRender`, `configs/modules_editor.json`, and `engine/aurora/resources.json`.
- **Breaking API adjustments (internal engine seams only)**:
  - `RgBlockDesc` / `ValidateBlockAgainstReflection` / `Get*BlockDesc()` / `ShaderHeaderTool` / `SlangFileSystemAdapter` / `IScenePrepareFeature` removed (zero production callers).
  - `GlobalVariantLayout.h` and `ShaderVariantAssembler.h` relocate from `<aurora/pipeline/...>` to `<aurora/shader/...>`.
  - `VegetationRenderFactory::Register` takes `std::shared_ptr<Impl>` (4 in-repo call sites updated in the same change).
- **CI / Runtime Performance**: Eliminates 4x empty shader variant compilation overhead for scene materials and restores the intended per-draw Set-3 fast path in `SceneRenderFeature`.
