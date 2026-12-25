# Design: Aurora Core Phase 2B — Unified Backends, +Y-Up Viewport & Push Constants

## Context

This change executes **Phase 2B** of the approved Aurora rendering core reorganization (`aurora_render_core_design.md`). Phase 2A established the pure-CPU backend boundary (`IRenderBackend`, `MockRenderBackend`), split `FrameGraphAnalysis`, added `FramePushConstants` to `FrozenFrameGraph`, and introduced zero-heap `GraphicsPipelineKey`. Phase 2B unifies coordinates, push-constant execution, and FrameGraph compiler architecture across Vulkan, DX12, and Metal while resolving all 9 pre-existing Vulkan DynamicRendering parallel-fragment GPU failures.

## Decisions

### 1. Unified `+Y up` Clip Space via Vulkan 1.1 Core Negative Viewport
- **Decision**: Set `VkViewport{0.f, float(h), float(w), -float(h), 0.f, 1.f}` in Vulkan raster draw encoding (`VK_KHR_maintenance1` is core since Vulkan 1.1, already below Aurora's baseline) and set `VulkanDevice::capability.clipSpaceYDown = false`.
- **Winding Proof**: Under `{0, h, w, -h}`, framebuffer Y is `y_fb = (h / 2) * (1 - y_ndc)`, matching DX12 and Metal identically. A standard CCW triangle in `+Y up` NDC (`(-1,-1) -> (1,-1) -> (-1,1)`) maps to `(0,h) -> (w,h) -> (0,0)`, whose Vulkan signed framebuffer area is `+wh/2 > 0` (`VK_FRONT_FACE_COUNTER_CLOCKWISE`), identical to DX12 (`FrontCounterClockwise = TRUE`) and Metal (`MTLWindingCounterClockwise`). This also fixes the pre-existing `VulkanConversion::FromFrontFace` raw-cast inversion (`FrontFace::CW=0 / CCW=1` vs `VK_FRONT_FACE_COUNTER_CLOCKWISE=0 / CLOCKWISE=1`) to map `FrontFace::CCW -> VK_FRONT_FACE_COUNTER_CLOCKWISE` explicitly.
- **Consumer Cleanup**: Remove all `API::VULKAN` Y-flip conditionals in:
  - `FrameComposer::AddOutput` (unconditional `logicalToClip` Y flip for all backends)
  - `UiRenderFeature.cpp` (unconditional `(1 - y) * 0.5f` scissor Y mapping)
  - `SceneRenderFeature.cpp` (`shadowControl.z = -1.f`)
  - `SceneTransparentRenderer.cpp` (`normalizedVp = vp`)
  - `SceneTsaaRenderer.cpp` (remove Vulkan matrix flip)
  - `EnvironmentRenderFeature.cpp` (`params.display.z = -1.f`)
  - Test fixtures hardcoding unflipped Vulkan `logicalToClip` / shadow polarity.
- **Shader Audit**: All 11 fullscreen passes use pixel-space `SV_Position` without interpolated UVs; `Decal`, `Gtao`, `Ssr`, `Tsaa`, `Motion`, and `GpuCull` already assume `+Y up` NDC (`ndc.y = 1 - uv.y * 2`), so negative viewport removes an existing Y-inversion bug on Vulkan.

### 2. Unified `VulkanGraphCompiler` (`IVulkanScopeEmitter` + `IVulkanBindingBackend`)
- **Problem**: `VulkanDynamicRenderingCompiler.cpp` (547L) and `VulkanRenderPassCompiler.cpp` (709L) duplicate `PrepareVulkanCompile`, non-raster pass lowering, draw chunk planning, barrier counting, and plan finalization, and couple directly to `VkDescriptorSet`.
- **Architecture**:
  - `IVulkanBindingBackend` (`VulkanBindingBackend.h` + `VulkanDescriptorSetBackend.cpp`):
    - `ResolveBindings(...)`: materializes/caches native bindings for a shader and `FrameBindingGroups`.
    - `FlushWrites(VulkanDevice&, DescriptorWriteBatch&)`: flushes batched updates.
    - `BindGraphics(const VulkanDeviceFunctions&, VkCommandBuffer, VulkanGraphicsBindState&, const VulkanDraw&)`: binds descriptor sets with layout/set/dynamic-offset deduplication and emits `vkCmdPushConstants` when `draw.pushConstants.size > 0`.
    - `BindCompute(const VulkanDeviceFunctions&, VkCommandBuffer, const VulkanComputeStep&)`: binds compute descriptor sets and emits `vkCmdPushConstants` when `step.pushConstants.size > 0`.
    - Phase 5 will drop `VulkanDescriptorHeapBackend` behind this interface without touching `VulkanGraphCompiler` or `IVulkanScopeEmitter`.
  - `IVulkanScopeEmitter` (`VulkanGraphCompiler.h`):
    - `VulkanDynamicScopeEmitter` (`VulkanDynamicScopeEmitter.cpp`): dynamic-rendering clear (`vkCmdBeginRendering`/`vkCmdEndRendering`), `VkRenderingAttachmentInfo`, `VK_KHR_dynamic_rendering_local_read`, and multi-segment parallel/inline execution.
    - `VulkanRenderPassScopeEmitter` (`VulkanRenderPassScopeEmitter.cpp`): `VulkanRenderPassCache` + `VulkanFramebufferCache`, `VkSubpassDependency2`, and `vkCmdBeginRenderPass2`/`vkCmdNextSubpass2`/`vkCmdEndRenderPass2`.
  - Single `VulkanGraphCompiler` (`VulkanGraphCompiler.cpp`) orchestrates `PrepareVulkanCompile` -> step emission -> `PlanVulkanDrawChunks` -> `FinalizeFragments` -> `resources.Finish` -> barrier telemetry -> encoder assembly.
- **Fixing All 9 Failing `VulkanModes/.../0` DynamicRendering Tests**:
  - When `VK_KHR_dynamic_rendering_local_read` is available, `RenderPassPlanner` merges consecutive compatible raster passes (e.g., 65-draw Pass 0 followed by 1-draw Passes 1..5 on the same target) into one `PlannedRenderPass`. `PlanVulkanDrawChunks` assigns parallel secondary fragments to Subpass 0 while leaving 1-draw subpasses inline.
  - Because `vkCmdBeginRendering` cannot mix `VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT` and inline draws inside one rendering scope, the previous compiler forced `step.requiresInline = true` and cleared all `encodeTasks`.
  - **Fix in `VulkanDynamicScopeEmitter`**: When `!step.requiresInline && !step.hasMemorylessAttachment` and subpasses contain both secondary (`fragments.count > 0`) and non-empty inline subpasses, partition `step.subpasses` into maximal contiguous execution segments (`{firstSubpass, subpassCount, isSecondary}`):
    - Segment 0 preserves original `loadOp`; subsequent segments use `VK_ATTACHMENT_LOAD_OP_LOAD`.
    - Earlier segments use `VK_ATTACHMENT_STORE_OP_STORE` (preserving `VK_ATTACHMENT_STORE_OP_NONE` for read-only depth); final segment preserves original `storeOp` and resolve fields.
    - Emit a `VkMemoryBarrier2` between consecutive segments (`COLOR_ATTACHMENT_WRITE -> COLOR_ATTACHMENT_READ|WRITE`, plus depth if writable).
    - Count `segments.size() - 1` inter-segment barriers in `totalBarrierCount`.
  - Serial frames (`workerCount == 1`) have zero secondary subpasses -> 1 segment -> zero split and zero extra barriers; TBDR local-read or memoryless passes stay `requiresInline = true` so tile residency is never broken.

### 3. Cross-Backend Push Constants (`PushConstantRange` + Slang + Vulkan/DX12/Metal)
- **Reflection Contract**:
  - Extend `PushConstantRange` (`Core.h`) with default-initialized `uint32_t nativeRegister = UINT32_MAX; uint32_t nativeSpace = 0;`.
  - Bump `ShaderReflection::kProtocolVersion` from `2` to `3` and serialize/hash `nativeRegister` and `nativeSpace` in `ShaderArtifact.cpp` and `ShaderCacheCodec.cpp`.
  - Update `SlangReflectionExtractor.cpp` to extract `[[vk::push_constant]] ConstantBuffer<T>` (and `[AuroraPushConstant]` if needed) into `reflection.pushConstants` across SPIR-V, DXIL (`nativeRegister = bN`, `nativeSpace = spaceS`), and MSL (`nativeRegister = [[buffer(N)]]`), enforcing `size > 0`, 4-byte alignment, and `size <= MAX_PUSH_CONSTANT_BYTES (128)`.
  - Update `ValidateFrameShader` (`FrameComposer.cpp`) to allow valid push-constant ranges (`<= 128B`, 4-byte aligned) instead of rejecting `!pushConstants.empty()`.
- **Vulkan**: `VulkanShader` already emits `VkPushConstantRange`; `VulkanDescriptorSetBackend` calls `vkCmdPushConstants` on graphics and compute when `pushConstants.size > 0`.
- **DX12**:
  - `D3D12Shader::Init` validates push-constant ranges (explicit `nativeRegister != UINT32_MAX`, 4-byte aligned, `<= 128B`, non-colliding with CBV bindings, shared `(nativeRegister, nativeSpace)` across VS/FS stages) and passes them to `D3D12RootSignature::Init`.
  - `D3D12RootSignature::Init` adds a `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` root parameter (checking the 64-DWORD root signature budget) and records `pushConstantRootParam` and `pushConstantDwords`.
  - `D3D12FrameEncoder` emits `SetGraphicsRoot32BitConstants` / `SetComputeRoot32BitConstants` when `pushConstants.size > 0`.
- **Metal**:
  - `MetalShader::Init` tracks explicit per-stage push-constant buffer slots (`pushConstantSlotVS`, `pushConstantSlotFS`, `pushConstantSlotCS`) from `PushConstantRange::nativeRegister` (falling back to the declare-last `PushConstantSlot()` convention when `nativeRegister == UINT32_MAX`), verifying no collision with `METAL_VERTEX_BUFFER_SLOT_BASE` or regular buffer slots.
  - `MetalFrameCompiler.mm` emits `[enc setVertexBytes:...]`, `[enc setFragmentBytes:...]`, `[enc setBytes:...]` directly on the native Metal command encoder.

### 4. D3D12FrameCompiler Decomposition (4 Focused Modules)
- Split `engine/aurora/rhi/dx12/src/rdg/D3D12FrameCompiler.cpp` (1,624L) into:
  1. `D3D12GraphInternal.h`: shared private barrier/state helpers (`Transition`, `Aliasing`, `Uav`, `BufferState`, `ImageState`, `D3D12CompileState`).
  2. `D3D12GraphResources.cpp`: capability/boundary validation, transient resource binding, descriptor heap materialization (`ResolveD3D12Bindings`), state tracking, and `FinalizeResources`.
  3. `D3D12PassLowering.cpp`: pass lowering (`BufferCopyPass`, `BufferImageCopyPass`, `ClearImagePass`, `FrameRasterPass` + MSAA/depth resolve, `FrameComputePass`, `FrameCustomPass`) and parallel batch partitioning (`Finish`).
  4. `D3D12FrameEncoder.cpp`: `EncodeD3D12Task`, `EncodeParallelBatch`, `EncodeCoordinatorBatch`, `EncodeSerial` with push-constant emission and draw-state deduplication (PSO, root signature, scissor, root descriptor tables, VB, IB).
  5. Thin `D3D12FrameCompiler.cpp`: `D3D12FrameCompiler::Compile` entry point.
- Keep `plan->elidedStoreOps = 0` (`dx12Policy.elideDeadTransientStores = false`), and keep `D3D12SwapChain::TryPresentFrame` async (`DXGI_PRESENT_DO_NOT_WAIT` + `D3D12Fence`, zero `WaitIdle`).

### 5. Direct Metal FrameGraph Binding Tables
- In `MetalFrameCompiler.mm`, replace `CachedMetalGroup { CounterPtr<ResourceGroup> group }` (which allocates `MetalResourceGroup` + `MetalDescriptorEncoder` + 3 `unordered_map`s and re-sorts buffers on every draw) with `MetalDirectBindingTable`:
  - Flat `std::vector<MetalDirectBufferBinding>`, `std::vector<MetalDirectTextureBinding>`, `std::vector<MetalDirectSamplerBinding>` pre-resolved to per-stage native MSL argument indices (`[[buffer(N)]]`, `[[texture(N)]]`, `[[sampler(N)]]`) at compile time.
  - Retain all existing validation invariants (buffer usage/alignment/stride/block size, texture shape/scalar type, Intel sampled-depth copy refresh, sampler comparison check, dynamic offset bounds).
  - Encode draws and compute dispatches directly via native `id<MTLRenderCommandEncoder>` / `id<MTLComputeCommandEncoder>` with per-slot state deduplication and inline `FramePushConstants` emission.
- `MetalSwapChain::TryPresentFrame` already submits asynchronously without blocking (`RetireFrame` polls `MTLCommandBufferStatusCompleted`); no blocking wait exists on the checked present path.

### 6. Legacy RHI Compatibility Boundary
- `Device`, `CommandBuffer`, `DirectFrameContext`, and `FrameCustomPass` remain intact in Phase 2B so `RendererRuntime` and all 81 `Aurora.RHITest` cases continue passing until Phase 3 migrates `RenderDeviceSession` onto `IRenderBackend`.

## Risks / Trade-offs

- **Low-level raw-NDC tests after negative viewport**: Tests drawing asymmetric clip-space coordinates directly without `logicalToClip` (e.g., upper-half vs lower-half triangles in `VulkanFrameCompilerTest` or `FrameGraphCompositionTest`) must be audited to verify they match DX12 `+Y up` orientation.
- **Apple Metal compilation**: Cannot compile ObjC++ `.mm` files on Windows; we perform strict manual syntax/type/ARC review of `MetalShader.{h,mm}` and `MetalFrameCompiler.{h,mm}` locally and rely on macOS CI to verify compilation and runtime tests.
- **Shader cache version bump**: Bumping `ShaderReflection::kProtocolVersion` to `3` cleanly invalidates older local DDC entries so `ShaderLocalCache` rebuilds artifacts with the extended `PushConstantRange` layout automatically.
