## Why

Following the L0–L4 Aurora render architecture overhaul (`7bc106dcc`), an audit of L1 RHI (`engine/aurora/rhi/`) uncovered a hot-path CPU bug and ~6,000+ LOC of half-retired Direct-Mode remnants, duplicated infrastructure, and test-only code compiled into production libraries:
1. `AnalyzeFrameGraph(*graph)` runs **twice back-to-back per frame** on all three native backends (`RhiFrameContextBase::Compile` discards its analysis result, then Vulkan/DX12/Metal each re-run the full 2,120-LOC RDG analysis pass from scratch).
2. `MockRenderBackend.{h,cpp}` (3,746 LOC, 0 production callers) is compiled unconditionally into production `Aurora.FrameBackend.Static` linked by shipping binaries.
3. Half-retired Direct-Mode APIs (`CommandBuffer::PipelineBarrier`, `Barrier.{h,cpp}`, `BlitEncoder`/`Encoder.h`, legacy `SwapChain` `Present`/`Resize`/`AcquireNextImage`, binary semaphore emulation, unchecked `Queue::Submit`, `Fence`/`Semaphore`/`CommandPool`/`Instance` legacy methods, `ThreadContext` subclasses, `D3D12RenderBackend::AllocateDescriptors`, `Shader::GetUniformPlan`/`ShaderDataProvider`) remain alive solely for generic readbacks (where Metal's `PipelineBarrier` is silently a no-op on blit encoders) and legacy tests.
4. `FrameUploadArena` (195 LOC) is 100% dead while four active timeline ring allocators copy-paste identical wrap-around/reclaim logic, `VulkanShader` allocates unused `VkDescriptorUpdateTemplate`s on every shader creation, `Backend*Desc` duplicates `Buffer/Image/Sampler::Descriptor`, `RenderBackendInit` retains 11 dead pre-multi-context fields, and cross-backend boilerplate (`UnregisterBindless`, QFOT barrier, `internalUploadPages`, `VulkanFramebufferCache`, single-backend slots in `RhiFrameContextBase`, dead types/helpers) inflates maintenance surface.

Cleaning L1 RHI now (PR A, before L2–L4 single-track consolidation in PR B) halves per-frame graph-compile CPU overhead, shrinks shipping binary footprint, fixes Metal's no-op readback barrier path, and leaves a minimal, strictly graph-driven RHI contract.

## What Changes

- **Single-Pass `AnalyzeFrameGraph` Forwarding**: Forward the `FrameGraphAnalysis` computed once in `RhiFrameContextBase::Compile` directly into `OnCompileGraph` and the Vulkan, DX12, and Metal frame compilers, eliminating the second full analysis pass per frame.
- **Test-Only `Aurora.FrameBackend.Mock.Static`**: **BREAKING** (build target boundary) Split `MockRenderBackend.{h,cpp}` out of production `Aurora.FrameBackend.Static` into `Aurora.FrameBackend.Mock.Static` gated by `SKY_BUILD_TEST`, linked only by test targets.
- **Unified `TimelineRingAllocator` & Remove Dead `FrameUploadArena`**: Delete dead `FrameUploadArena.{h,cpp}` and extract a single `TimelineRingAllocator` in `engine/aurora/rhi/common/` shared by `RhiRenderBackendBase`'s device upload ring, `RhiFrameContextBase::PersistentRing` (upload + readback), `D3D12FrameContext::DescriptorRing` (resource + sampler), and `MockRenderBackend`.
- **Native Backend Readbacks & Full Direct-Mode Retirement**: **BREAKING** (internal RHI surface)
  - Replace `RhiFrameContextBase`'s `CommandBuffer::PipelineBarrier` + `BlitEncoder` readback path with a backend virtual hook `OnRecordReadbacks` using native Vulkan (`VulkanSync` + `vkCmdCopy*`), DX12 (`ResourceBarrier` + `CopyBufferRegion`/`CopyTextureRegion`), and Metal (`MTLBlitCommandEncoder`, eliminating Metal's no-op `PipelineBarrier` on blit encoders); encode `MetalFrameCompiler` copy steps directly via `MTLBlitCommandEncoder`.
  - Remove `Barrier.{h,cpp}`, `Encoder.h`, `{Vulkan,D3D12,Metal}Encoder.{h,cpp/mm}`, `CommandBuffer::PipelineBarrier`, `BarrierInfo`/`MemoryBarrierInfo`/`BufferBarrierInfo`/`ImageBarrierInfo`, and legacy `SwapChain` Direct-Mode protocol (`SwapChainStatus`, `AcquireNextImage`, `Present`, `Resize`, `GetStatus`, `GetSurfaceSize`, `directProtocol` guards, DX12/Metal binary semaphore emulation, `MetalDevice::GetCommandQueue`).
  - Remove dead Direct-Mode methods/classes: `Queue::Submit`, `Fence::{Reset,IsSignaled,WaitFor,WaitAndReset}`, `CommandPool::Reset`, `D3D12CommandBuffer::ResetAllocator`, `Semaphore::{Wait,GetCurrentValue}`, `Instance::Init`, `Instance::DeviceSession::GetEpoch`/`nextEpoch`, `VulkanContext`/`D3D12Context`/`MetalThreadContext`, `D3D12RenderBackend::AllocateDescriptors` + `activeContexts`, `VulkanDevice::CreatePipelineState`/`D3D12Device::CreatePipelineState`, `ShaderBuild::CreateShaderFunctionFromResult`, and `Shader::{GetUniformPlan,PackUniformData}` / `ShaderDataProvider` / `ShaderBinaryProvider` / `const Shader &` parameter transaction overloads.
- **Slim `Device` ↔ `IRenderBackend` Seam & `RenderBackendInit`**: **BREAKING** (init struct & descriptor aliases)
  - Remove 11 dead pre-multi-context fields from `RenderBackendInit`, duplicate `initInfo` members in Vulkan/DX12 backends, and redundant double `forceDisable*` patching (enforce single application in `RhiRenderBackendBase::InitBase`).
  - Unify `BackendBufferDesc` / `BackendImageDesc` / `BackendSamplerDesc` onto `Buffer::Descriptor` / `Image::Descriptor` / `Sampler::Descriptor` (with unconditional `debugName` on buffer/image descriptors and defaulted `operator==` on `Sampler::Descriptor`), removing the 4 field-by-field converters in `RhiRenderBackendBase.cpp`.
  - Lift 3× duplicated `UnregisterBindless` deferred-retire logic into `RhiRenderBackendBase` via `OnBeginRetireBindless`/`OnFinishRetireBindless` hooks.
- **Driver Waste, Cross-Backend Dedup & Dead Types**:
  - Remove unused `VkDescriptorUpdateTemplate` allocation/destruction in `VulkanShader`, `vkCreate/DestroyDescriptorUpdateTemplate` pointers, and dead `VulkanBindingPlan` slot/dynamic/logical fields; fix `VulkanShader::specialization` shadowing base `Shader::specialization`.
  - Deduplicate `VulkanRenderBackend::RecordQfotAcquires` and `VulkanFrameContext::RecordQfotAcquireBarrier` into one shared helper; remove duplicate `internalUploadPages` sets in Vulkan/DX12 (query `RhiRenderBackendBase::IsInternalUploadPage` directly); lift identical `AllocateFrameUpload` byte telemetry tracking into `RhiFrameContextBase`.
  - Replace 308-LOC `VulkanFramebufferCache` with `FrameObjectCache` (adding `EraseIf(Predicate)` invalidation).
  - Move single-backend leaks out of `RhiFrameContextBase` (`AllocatePlanCommand`/pool into `MetalFrameContext`; tight-copy `scratchBuffer` into `D3D12FrameContext`), remove duplicate teardown and redundant `PollParallelBatch` resets, inline trivial `VulkanRenderPassApi` 1-liners, and prune dead structs/enums/flags/conversion helpers across `Core.h`, `BackendTypes.h`, `Device.h`, `PipelineState.h`, `FrameTransientPool.h`, `FrameEncodingDispatcher.h`, `VulkanConversion`, `D3D12Conversion`, `MetalState`, `MetalShader`, `D3D12RootSignature`, `VulkanImage`, `VulkanDevice`, and `BindlessSlotTable`.
- **Preserved Invariants**: Keep `VulkanSync` sync2→sync1 fallback and `VulkanConfig` downgrade switches, `VulkanRenderPassScopeEmitter` TBDR RenderPass2 + DynamicRendering dual path, DX12 non-SM6.6 fallback and factory-scoped debug layer, Metal `MTLResidencySet`/`MTLHeap` tiering and `MTLSharedEventListener`, `DeviceCapability::clipSpaceYDown == false`, `AppendTileLocalReadVariants`, and `FrameGraphArena` (deferred to PR B).

## Capabilities

### New Capabilities
- None.

### Modified Capabilities
- `aurora-rhi`: Update RHI execution, upload ring, Direct-Mode retirement, single-pass `AnalyzeFrameGraph`, `Aurora.FrameBackend.Mock.Static` test isolation, `RenderBackendInit`, and descriptor unification requirements.

## Impact

- **Code**: `engine/aurora/rhi/{interface,common,vulkan,dx12,metal,test}/`, `engine/aurora/core/{include,src,test}/` (`RendererRuntime.cpp`, `ShaderBuild.{h,cpp}`, `FrameGraphBuilder.{h,cpp}`, `FrameComposer.cpp`, `FrameAllocationTest.cpp`, CPU/GPU tests linking `Aurora.FrameBackend.Mock.Static`), `plugins/vegetation/adaptor/CMakeLists.txt`, and `python/tests/test_aurora_configuration.py`.
- **APIs**: Removes dead Direct-Mode RHI APIs (`Barrier.h`, `Encoder.h`, `BlitEncoder`, `CommandBuffer::PipelineBarrier`, legacy `SwapChain` Direct-Mode methods, `Queue::Submit`, legacy `Fence`/`Semaphore`/`Instance` methods, `FrameUploadArena`, `RenderBackendInit` obsolete fields, `Shader::GetUniformPlan`/`ShaderDataProvider`).
- **Build & Footprint**: Shipping binaries no longer compile or link `MockRenderBackend` (3,746 LOC); per-frame graph compilation executes `AnalyzeFrameGraph` once instead of twice; Vulkan shaders no longer allocate unused `VkDescriptorUpdateTemplate` driver objects.
