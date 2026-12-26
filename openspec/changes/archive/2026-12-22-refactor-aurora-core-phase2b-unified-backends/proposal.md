# Change: Refactor Aurora Core Phase 2B — Unified Backends, +Y-Up Viewport & Push Constants

## Why

Following Phase 2A's `FrameGraphAnalysis` decomposition, `IRenderBackend` / `MockRenderBackend` contract foundation, `FramePushConstants` data model, and zero-heap `GraphicsPipelineKey`, the three native FrameGraph backends (`Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal`) still exhibit four structural flaws from iterative feature work:

1. **Divergent clip-space Y conventions**: Vulkan reports `clipSpaceYDown = true` and uses a positive-height viewport, forcing `API::VULKAN` Y-flip branches across `FrameComposer`, `UiRenderFeature`, `SceneRenderFeature`, `SceneTransparentRenderer`, `SceneTsaaRenderer`, `EnvironmentRenderFeature`, and multiple test fixtures—while fullscreen shaders (`Decal`, `Gtao`, `Ssr`, `Tsaa`, `Motion`, `GpuCull`) already reconstruct `+Y up` NDC.
2. **Duplicated Vulkan compilers & 9 failing DynamicRendering parallel-fragment GPU tests**: `VulkanDynamicRenderingCompiler.cpp` (547L) and `VulkanRenderPassCompiler.cpp` (709L) duplicate the compile pipeline skeleton, hardcode `VkDescriptorSet` binding with no backend seam for Phase 5 `VK_EXT_descriptor_heap`, and force mixed secondary+inline merged `vkCmdBeginRendering` scopes (`VK_KHR_dynamic_rendering_local_read`) back to serial inline execution—breaking all 9 `VulkanModes/.../0` parallel-fragment tests in `Aurora.Renderer.GpuSubmissionTest`.
3. **Monolithic D3D12 compiler & unimplemented push constants**: `D3D12FrameCompiler.cpp` (1,624L) mixes resource state tracking, pass lowering, and command-list encoding in one file without draw-state deduplication, while `D3D12ShaderFunction` / `D3D12RootSignature` and `FrameComposer` still reject push constants even though `FramePushConstants` was added to `FrozenFrameGraph` in Phase 2A.
4. **Heavyweight Metal binding indirection & unemitted push constants**: `MetalFrameCompiler.mm` allocates a `MetalResourceGroup` + `MetalDescriptorEncoder` (with `std::unordered_map` and per-draw `std::sort`) for every logical binding group on the FrameGraph hot path and does not emit `FramePushConstants`.

## What Changes

- **Unified `+Y up` Coordinate System (All Backends)**:
  - Switch `VulkanGraphResources::EncodeVulkanDraws` to Vulkan 1.1 core negative viewport (`{0, height, width, -height, 0, 1}`), preserving `VK_FRONT_FACE_COUNTER_CLOCKWISE` parity with DX12 and Metal without flipping winding.
  - Set `VulkanDevice::capability.clipSpaceYDown = false`.
  - Remove all `API::VULKAN` Y-flip branches in `FrameComposer`, `UiRenderFeature`, `SceneRenderFeature`, `SceneTransparentRenderer`, `SceneTsaaRenderer`, `EnvironmentRenderFeature`, and test fixtures, verifying pixel parity between Vulkan and DX12.
- **Unified `VulkanGraphCompiler` (`IVulkanScopeEmitter` + `IVulkanBindingBackend`) & Parallel DynamicRendering Fix**:
  - Introduce `IVulkanBindingBackend` (`VulkanDescriptorSetBackend` as Phase 2 concrete implementation, reserving the Phase 5 `VK_EXT_descriptor_heap` seam) for binding resolution, graphics/compute descriptor binding with state dedup, and `vkCmdPushConstants` emission.
  - Unify `VulkanDynamicRenderingCompiler` and `VulkanRenderPassCompiler` into a single `VulkanGraphCompiler` delegating native scope emission to `IVulkanScopeEmitter` (`VulkanDynamicScopeEmitter` vs `VulkanRenderPassScopeEmitter`).
  - Split mixed secondary+inline non-local-read, non-memoryless merged `DynamicRasterStep`s into consecutive `vkCmdBeginRendering` execution segments with inter-segment attachment barriers, fixing all 9 pre-existing `VulkanModes/.../0` GPU test failures while keeping single-scope fusion for serial and TBDR local-read passes.
- **Modular D3D12 Compiler & Cross-Backend Push Constants**:
  - Extend `PushConstantRange` with optional native address metadata (`nativeRegister`, `nativeSpace`) and bump `ShaderReflection::kProtocolVersion`, updating `ShaderArtifact`, `ShaderCacheCodec`, `SlangReflectionExtractor`, and `ValidateFrameShader`.
  - Decompose `D3D12FrameCompiler.cpp` into 4 focused modules (`D3D12GraphInternal.h`, `D3D12GraphResources.cpp`, `D3D12PassLowering.cpp`, `D3D12FrameEncoder.cpp`, plus thin `D3D12FrameCompiler.cpp`).
  - Implement D3D12 32-bit root constants (`D3D12RootSignature`, `D3D12Shader`, `D3D12FrameEncoder`), add draw-state deduplication (scissor/tables/VB/IB), keep `elidedStoreOps` honest (`0`), and confirm non-blocking `D3D12SwapChain::TryPresentFrame`.
- **Direct Metal FrameGraph Binding Tables & Push Constants**:
  - Update `MetalShader` to resolve explicit per-stage push-constant buffer slots when reflected and emit `FramePushConstants` in `MetalFrameCompiler.mm` via `setVertexBytes`/`setFragmentBytes`/`setBytes`.
  - Replace per-binding-group `MetalResourceGroup` + `DescriptorEncoder` allocation on the FrameGraph hot path in `MetalFrameCompiler.mm` with flat direct Metal buffer/texture/sampler binding tables and per-slot state deduplication.

## Impact

- Affected specs: `aurora-rhi`
- Affected code:
  - `engine/aurora/rhi/interface/` (`Core.h`, `ShaderReflection.h`, `ShaderArtifact.cpp`)
  - `engine/aurora/shader/` (`SlangReflectionExtractor.cpp`, `test/`)
  - `engine/aurora/core/` (`ShaderCacheCodec.cpp`, `FrameComposer.cpp`, `test/`)
  - `engine/aurora/rhi/vulkan/` (`VulkanDevice.cpp`, `VulkanConversion.cpp`, `VulkanShader.{h,cpp}`, `src/rdg/*`)
  - `engine/aurora/rhi/dx12/` (`D3D12RootSignature.{h,cpp}`, `D3D12ShaderFunction.cpp`, `src/rdg/*`)
  - `engine/aurora/rhi/metal/` (`MetalShader.{h,mm}`, `MetalEncoder.{h,mm}`, `src/rdg/MetalFrameCompiler.{h,mm}`)
  - `engine/aurora/pipeline/` (`SceneRenderFeature.cpp`, `SceneTransparentRenderer.cpp`, `SceneTsaaRenderer.cpp`, `test/`)
  - `engine/weather/render/` (`EnvironmentRenderFeature.cpp`, `native_test/`)
  - `engine/aurora/adaptor/` (`src/renderer/UiRenderFeature.cpp`, `test/RendererHostTest.cpp`)
  - `engine/aurora/rhi/test/` (`VulkanFrameCompilerTest.cpp`, `D3D12FrameCompilerTest.cpp`, `FrameGraphCompositionTest.cpp`)
- Legacy RHI compatibility boundary: `Device`, `CommandBuffer`, `DirectFrameContext`, and `FrameCustomPass` remain intact in Phase 2B so `RendererRuntime` and `Aurora.RHITest` stay green until Phase 3 migrates `RenderDeviceSession` onto `IRenderBackend`.
