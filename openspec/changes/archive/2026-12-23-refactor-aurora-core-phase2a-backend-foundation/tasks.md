## 1. Decompose `FrameGraphAnalysis.cpp` & Add Inline `FramePushConstants` IR

- [x] 1.1 Create `aurora/rdg/GraphIntervalSet.h` and `GraphIntervalSet.cpp` (coalesced byte intervals & subresource overlap helpers) and switch `RenderPassPlanner.cpp` to share it
- [x] 1.2 Split `FrameGraphAnalysis.cpp` into `GraphValidator.cpp`, `GraphBindingChecker.cpp`, and `GraphCullingAndLifetimes.cpp` (with private `GraphAnalysisInternal.h`) and delete monolithic `FrameGraphAnalysis.cpp`
- [x] 1.3 Add `FramePushConstants` (`<= 128B`, 4-byte aligned) to `RasterDraw` and `FrameComputePass` in `FrozenFrameGraph.h` and validate bounds/alignment/reflection in `GraphBindingChecker.cpp`

## 2. Backend Contracts (`aurora/backend/`) & Common Zero-Allocation Primitives

- [x] 2.1 Add `aurora/backend/{BackendTypes.h,BindlessTypes.h,IRenderBackend.h}` under `engine/aurora/rhi/interface/include/aurora/backend/`
- [x] 2.2 Implement `GraphicsPipelineKey.h` (zero-heap fixed-capacity POD + 64-bit FNV-1a hash) and switch `FrameObjectCache::FramePipelineKey` to wrap it
- [x] 2.3 Implement `FrameGraphArena.{h,cpp}`, `FrameUploadArena.{h,cpp}`, `SerialRetirementQueue.{h,cpp}`, and `MockRenderBackend.{h,cpp}` in `Aurora.FrameBackend.Static`
- [x] 2.4 Upgrade `FrameTransientPool.{h,cpp}` with descriptor-keyed `TransientMemoryRequirements` caching and lock-free GPU heap/resource creation under reserved budgets
- [x] 2.5 Add headless CPU unit tests (`BackendCommonTest.cpp`, `MockRenderBackendTest.cpp`) to `Aurora.RHI.CpuTest`

## 3. Retire Legacy OOP `aurora/resource/*` & Dead `adaptor` Factories

- [x] 3.1 Create pure-CPU `engine/aurora/core/include/aurora/resource/AssetTags.h` (preserving `Mesh`/`Texture`/`Material`/`MaterialInstance` asset tags, `MaterialPropertyType = ShaderValueType`, `MaterialRenderState`, `MaterialTechnique`, and helper functions)
- [x] 3.2 Update `ImageAsset.h`, `MaterialAsset.h`, `MaterialInstanceAsset.h`, `MeshAsset.h`, `LodGroup.h`, and `MaterialEditorView.h` to use `AssetTags.h`
- [x] 3.3 Delete the 10 legacy OOP `aurora/resource/*` headers, dead `adaptor` factories (`ImageResource.h`, `ImageAsset.cpp`, `MaterialResource.h`, `MaterialAsset.cpp`), and dead OOP resource tests (preserving `MaterialSchema`, `LodGroup`, `Skin`, and `FrameGraphComposition` tests)

## 4. Verification

- [x] 4.1 Run `openspec validate refactor-aurora-core-phase2a-backend-foundation`, `python python/tests/test_cmake_source_ownership.py`, and ASCII-only compliance checks
- [x] 4.2 Reconfigure CMake, build all affected targets (`Aurora.RHI.CpuTest`, `Aurora.RHITest`, `Aurora.CoreTest`, `Aurora.Core.GpuTest`, `Aurora.ShaderTest`, `Aurora.PipelineTest`, `Aurora.AdaptorTest`, `Aurora.CookTest`, `Aurora.Renderer.*`, `Aurora.Render.Editor`, `Terrain*`, `Vegetation*`), and run CPU + GPU verification suites
