## Why

Before unifying Vulkan/DX12/Metal backend compilers and flipping coordinates to unified `+Y up` in Phase 2B, the shared FrameGraph analysis, common backend infrastructure, and legacy resource headers need a clean foundation:
- `FrameGraphAnalysis.cpp` (2,060 lines) concentrates interval math, validation, binding checks, and culling in one monolith and duplicates interval logic already implemented in `RenderPassPlanner.cpp`.
- `FrameObjectCache::FramePipelineKey` deep-copies `RasterDraw` (heap-allocating `std::vector`s and `std::string`s on every lookup), `FrameTransientPool` re-queries device memory requirements every frame and allocates GPU memory while holding its pool mutex, and `common` lacks `FrameGraphArena`, `FrameUploadArena`, `SerialRetirementQueue`, and `MockRenderBackend`.
- `engine/aurora/core/include/aurora/resource/*` still carries ~1,600 lines of unused `Device*`-holding OOP wrappers (`Buffer`, `Texture`, `RenderGeometry`, `Material`, `Mesh`) plus dead `Create*FromAsset` factories in `adaptor`.

## What Changes

- **Decompose `FrameGraphAnalysis.cpp` (2,060L -> 4 focused modules) & share `GraphIntervalSet`**:
  - Split `engine/aurora/rhi/interface/src/rdg/FrameGraphAnalysis.cpp` into `GraphIntervalSet.{h,cpp}` (reused by `RenderPassPlanner.cpp`), `GraphValidator.cpp`, `GraphBindingChecker.cpp`, and `GraphCullingAndLifetimes.cpp`.
  - Add inline `FramePushConstants` (`<= 128B`, 4-byte aligned) to `RasterDraw` and `FrameComputePass` in `FrozenFrameGraph.h` with reflection range validation in `GraphBindingChecker.cpp`.
- **Add `aurora/backend/` contracts & zero-allocation `Aurora.FrameBackend.Static` primitives**:
  - Introduce `aurora/backend/{BackendTypes.h,BindlessTypes.h,IRenderBackend.h}` defining generational+epoch `BackendHandle<Tag>` values, `BackendCapabilities`, `BindlessHandle`, `PushConstantData`, `ReadbackRequest`/`CompletedReadback`, `StreamingUploadBatch`, and the minimal Graph-driven `IRenderBackend` boundary.
  - Add `GraphicsPipelineKey.h` (zero-heap fixed-capacity POD + 64-bit FNV-1a hash, backing `FrameObjectCache::FramePipelineKey`), `FrameGraphArena.{h,cpp}`, `FrameUploadArena.{h,cpp}`, `SerialRetirementQueue.{h,cpp}`, and deterministic CPU `MockRenderBackend.{h,cpp}`.
  - Optimize `FrameTransientPool.{h,cpp}` with a descriptor-keyed `TransientMemoryRequirements` hash cache and lock-free GPU heap/resource creation outside `mutex`.
- **Retire legacy OOP `aurora/resource/*` & dead `adaptor` factories**:
  - Introduce lightweight pure-CPU `aurora/resource/AssetTags.h` (keeping `AssetTraits<Mesh/Texture/Material/MaterialInstance/LodGroup>` and `MaterialRenderState`/`MaterialPropertyType` intact without `Device*` or `Queue*`).
  - Delete 10 legacy OOP `aurora/resource/*` headers, dead `adaptor` factories (`ImageResource.h`, `ImageAsset.cpp`, `MaterialResource.h`, `MaterialAsset.cpp`), and dead OOP resource tests (preserving `MaterialSchema`, `LodGroup`, `Skin`, and `FrameGraphComposition` tests).

## Capabilities

### New Capabilities
<!-- None; all changes extend existing aurora-rhi capabilities cleanly. -->

### Modified Capabilities
- `aurora-rhi`: Modular 4-file FrameGraph analysis sharing `GraphIntervalSet`, inline `FramePushConstants` (`<= 128B`) validation on `RasterDraw`/`FrameComputePass`, `aurora/backend/` `IRenderBackend`/`BackendHandle`/`BindlessHandle` contracts, zero-allocation `GraphicsPipelineKey`/`FrameGraphArena`/`FrameUploadArena`/`SerialRetirementQueue`/`MockRenderBackend`, cached & lock-reduced `FrameTransientPool`, and retirement of legacy `Device*`-holding OOP `aurora/resource/*` headers.

## Impact

- **Affected targets**: `Aurora.RHI.Interface`, `Aurora.RHI.Static`, `Aurora.FrameBackend.Static`, `Aurora.ResourceData.Static`, `Aurora.Core.Static`, `Aurora.Adaptor.Static`, `Aurora.Render.Editor`, and test suites `Aurora.RHI.CpuTest`, `Aurora.CoreTest`, `Aurora.Core.GpuTest`, `Aurora.AdaptorTest`, `Aurora.PipelineTest`.
- **Zero backend behavior regression**: Vulkan, DX12, and Metal continue compiling and passing all existing CPU and GPU tests while Phase 2B transitions them onto the unified `+Y up` coordinate system and refactored compilers.
