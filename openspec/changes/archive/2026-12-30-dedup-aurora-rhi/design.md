## Context

After `7bc106dcc` (`refactor(aurora): overhaul L0-L4 render architecture, multi-context RHI, and fail-fast lifecycle`), `engine/aurora/rhi/` is exclusively graph-driven in production (`IRenderBackend` / `IFrameContext` + `FrozenFrameGraph`), yet still carries ~6,000+ LOC of transitional Direct-Mode scaffolding, duplicate utilities, and a 3,746-LOC test double (`MockRenderBackend`) linked into production `Aurora.FrameBackend.Static`.

Worse, a hot-path CPU bug was introduced across the `RhiFrameContextBase` ↔ backend compiler seam: `RhiFrameContextBase::Compile` calls `AnalyzeFrameGraph(*graph)` to extract `passResourceUses` for handle resolution, discards the rest of `FrameGraphAnalysis`, and invokes `OnCompileGraph(slot, graph, resolved)` — causing `VulkanGraphResources`, `D3D12FrameCompiler`, and `MetalFrameCompiler` to re-run the entire 2,120-LOC RDG validation, binding check, interval tracker, culling, and lifetime analyzer a **second time** on every frame.

Additionally, `RhiFrameContextBase`'s generic readback recording is the sole production caller keeping `CommandBuffer::PipelineBarrier`, `Barrier.{h,cpp}`, and `BlitEncoder` (`Encoder.h`) alive — and on Metal, `MetalCommandBuffer::FlushPendingBarriers` hits `case ActiveEncoderKind::Blit: break;` (a silent no-op).

## Goals / Non-Goals

**Goals:**
1. Execute `AnalyzeFrameGraph(*graph)` **once** per `IFrameContext::Compile` across Vulkan, DX12, and Metal.
2. Isolate `MockRenderBackend.{h,cpp}` into test-only `Aurora.FrameBackend.Mock.Static` (gated by `SKY_BUILD_TEST`), shrinking shipping `Aurora.FrameBackend.Static` by 3,746 LOC and enforcing the boundary in `python/tests/test_aurora_configuration.py`.
3. Replace generic `PipelineBarrier` + `BlitEncoder` readbacks with a backend-native `OnRecordReadbacks` virtual hook and delete all remaining dead Direct-Mode APIs (`Barrier.{h,cpp}`, `Encoder.h`, `*Encoder`, `CommandBuffer::PipelineBarrier`, legacy `SwapChain` Direct-Mode protocol + DX12/Metal binary semaphore emulation, `Queue::Submit`, legacy `Fence`/`Semaphore`/`CommandPool`/`Instance` methods, `ThreadContext` subclasses, `D3D12RenderBackend::AllocateDescriptors`, `Shader::GetUniformPlan`/`ShaderDataProvider`).
4. Replace dead `FrameUploadArena.{h,cpp}` and 4 copy-pasted ring allocators with one shared `TimelineRingAllocator` in `engine/aurora/rhi/common/`.
5. Slim `Device` ↔ `IRenderBackend` seams: unify `Backend{Buffer,Image,Sampler}Desc` onto `{Buffer,Image,Sampler}::Descriptor`, remove 11 dead fields from `RenderBackendInit`, apply `forceDisable*` overrides in one place (`RhiRenderBackendBase::InitBase`), lift `UnregisterBindless` deferred retire and `AllocateFrameUpload` byte telemetry into common base classes, remove duplicate `internalUploadPages` sets, replace `VulkanFramebufferCache` with `FrameObjectCache::EraseIf`, eliminate unused `VkDescriptorUpdateTemplate` driver allocations, deduplicate Vulkan QFOT acquire barrier helpers, move backend-specific slot members out of `RhiFrameContextBase`, and prune dead types/enums/helpers.

**Non-Goals:**
- **Do NOT touch keep-list paths**: `VulkanSync` sync2→sync1 fallback and `VulkanConfig` downgrade switches; `VulkanRenderPassScopeEmitter` TBDR RenderPass2 + DynamicRendering dual path; DX12 non-SM6.6 fallback and factory-scoped debug layer; Metal `MTLResidencySet`/`MTLHeap` tiering and `MTLSharedEventListener`; `DeviceCapability::clipSpaceYDown == false`; `AppendTileLocalReadVariants`.
- **Do NOT combine Vulkan per-context waiter threads**: keeping per-context waiter threads avoids dynamic semaphore-set wake churn and race risk.
- **Do NOT refactor L2–L4 renderer/pipeline/adaptor**: L2–L4 single-track consolidation (`FindTextureHandleByKey`, `ISceneRenderExtension`, `FrameSubpassChain`, `PassResourceBindings` named path, `FrameGraphArena` relocation) belongs in follow-up PR B.

## Decisions

### D1. Single-Pass `AnalyzeFrameGraph` Forwarding
- **Choice**: Extend `RhiFrameContextBase::OnCompileGraph` signature to accept `const FrameGraphAnalysis &analysis` (or `FrameGraphAnalysis &&analysis` moved from `RhiFrameContextBase::Compile`) and pass it directly into `VulkanGraphResources::Compile` / `D3D12FrameCompiler::Compile` / `MetalFrameCompiler::Compile`.
- **Verification**: Add a testable instrumentation seam or compile-time/runtime analysis-invocation counter (e.g., `FrameGraphTelemetry::analysisPassCount` or `AnalyzeFrameGraphInvocationCount()` counter / `RhiFrameContextBase` + backend contract test) verifying that `IFrameContext::Compile` invokes `AnalyzeFrameGraph` strictly once (never twice) on native backends while producing bit-identical compiled plans and validation errors.
- **Alternative considered**: Caching `FrameGraphAnalysis` inside `FrozenFrameGraph` via `mutable` + `once_flag`. Rejected because `FrozenFrameGraph` is a pure immutable data value (may be re-analyzed against different contexts/tests) and forwarding by parameter is zero-overhead, zero-locking, and explicit.

### D2. Test-Only `Aurora.FrameBackend.Mock.Static`
- **Choice**: Move `MockRenderBackend.{h,cpp}` in `engine/aurora/rhi/common/CMakeLists.txt` into a separate `if (SKY_BUILD_TEST)` static target `Aurora.FrameBackend.Mock.Static` linking `PUBLIC Aurora.FrameBackend.Static`. Update the test targets that include `<common/MockRenderBackend.h>` (`Aurora.RHI.CpuTest`, `Aurora.CoreTest`, `Aurora.Core.GpuTest`, `Aurora.Renderer.*Test`, `VegetationAdaptorTest`, etc.) to link `Aurora.FrameBackend.Mock.Static`.
- **Guard**: Extend `python/tests/test_aurora_configuration.py` to assert `MockRenderBackend.cpp` is never owned by `Aurora.FrameBackend.Static` and no production target transitively links `Aurora.FrameBackend.Mock.Static`.

### D3. Unified `TimelineRingAllocator` & Removal of `FrameUploadArena`
- **Choice**: Create `engine/aurora/rhi/common/TimelineRingAllocator.h` implementing a pure-CPU wrap-around aligned bump ring with FIFO `(endOffset, ticket)` reclamation (`Init(capacity)`, `TryAllocate(size, alignment, out)`, `Commit(endOffset, ticket)`, `Reclaim(completedTicket)`, `Reset()`, `Capacity()`, `UsedBytes()`, `HighWaterBytes()`).
- **Consumers**:
  1. `RhiRenderBackendBase` device upload ring (`TryPlaceDeviceUploadLocked` / `ReclaimDeviceUploadRingLocked`)
  2. `RhiFrameContextBase` `PersistentRing` (`uploadRing`, `readbackRing`)
  3. `D3D12FrameContext` `DescriptorRing` (`resRing`, `smpRing`)
  4. `MockRenderBackend` upload rings
- Delete `engine/aurora/rhi/common/FrameUploadArena.{h,cpp}` (195 LOC, 0 prod callers).

### D4. Native Backend `OnRecordReadbacks` & Full Direct-Mode Retirement
- **Choice**: Define a lightweight `PreparedReadbackCopy` struct in `RhiFrameContextBase.h` (buffer copy or image-to-buffer copy with source native object, known pre/post buffer state or image layout, aligned staging buffer/offset/rowTexels, subresource range) and a pure/default virtual hook:
  `FrameOperationResult OnRecordReadbacks(uint32_t slotIndex, std::span<const PreparedReadbackCopy> copies, CommandBufferPtr &outCommandBuffer, std::vector<RefObject *> &extraPins)`.
  - **Vulkan (`VulkanFrameContext`)**: Allocates/resets per-slot readback `VkCommandBuffer`, records pre-copy barriers via `VulkanSync` (honoring `allowSynchronization2` sync2→sync1 fallback!), issues `vkCmdCopyBuffer` / `vkCmdCopyImageToBuffer`, and records post-copy restore barriers via `VulkanSync`.
  - **DX12 (`D3D12FrameContext`)**: Allocates/resets per-slot readback `ID3D12GraphicsCommandList`, emits native `D3D12_RESOURCE_BARRIER` transitions, calls `CopyBufferRegion` / `CopyTextureRegion` (respecting `lcm(256, blockSize)` row pitch and compressed block alignment), and emits post-copy restore barriers.
  - **Metal (`MetalFrameContext`)**: Allocates/resets per-slot readback `MTLCommandBuffer`, opens a native `MTLBlitCommandEncoder`, calls `copyFromBuffer:` / `copyFromTexture:...toBuffer:`, and closes encoding cleanly (plus `MetalFrameCompiler.mm` replaces its 2 `CreateBlitEncoder()` calls with direct `MTLBlitCommandEncoder` encoding, matching `MetalSampledDepthCopyStep` right below it). Note: Metal tracks texture/buffer hazards automatically on tracked storage and across sequential encoders in a command buffer; for untracked/aliased resources, explicit `MTLBlitCommandEncoder` encoding ensures copies execute cleanly without relying on a no-op `PipelineBarrier`.
- Once readbacks use `OnRecordReadbacks`, delete:
  - `Barrier.h`, `Barrier.cpp`, `Encoder.h`, `{Vulkan,D3D12,Metal}Encoder.{h,cpp/mm}`, `CommandBuffer::PipelineBarrier`, `BarrierInfo`/`MemoryBarrierInfo`/`BufferBarrierInfo`/`ImageBarrierInfo`.
  - Legacy `SwapChain` Direct-Mode methods (`SwapChainStatus`, `AcquireNextImage`, `Present`, `Resize`, `GetStatus`, `GetSurfaceSize`, `directProtocol` guards) and DX12/Metal binary semaphore emulation (`AdvanceBinarySignalValue`, `GetBinaryWaitValue`, `MetalDevice::GetCommandQueue`).
  - Legacy Direct-Mode methods/classes: `Queue::Submit`, `Fence::{Reset,IsSignaled,WaitFor,WaitAndReset}`, `CommandPool::Reset`, `D3D12CommandBuffer::ResetAllocator`, `Semaphore::{Wait,GetCurrentValue}`, `Instance::Init`, `Instance::DeviceSession::GetEpoch`/`nextEpoch`, `VulkanContext`/`D3D12Context`/`MetalThreadContext`, `D3D12RenderBackend::AllocateDescriptors` + `activeContexts`, `VulkanDevice::CreatePipelineState`/`D3D12Device::CreatePipelineState`, `ShaderBuild::CreateShaderFunctionFromResult`, and `Shader::{GetUniformPlan,PackUniformData}` / `ShaderDataProvider` / `ShaderBinaryProvider` / `const Shader &` parameter overloads.

### D5. Descriptor Unification, `RenderBackendInit` Slimming & Cross-Backend Dedup
- **Descriptor unification**: Add unconditional `const char *debugName = nullptr;` to `Buffer::Descriptor` and `Image::Descriptor` (native backends still only apply debug labels under `#if SKY_ENABLE_RESOURCE_NAME`, replacing `.name` with `.debugName`) and defaulted `bool operator==(const Descriptor &) const = default;` to `Sampler::Descriptor`. In `BackendTypes.h`, replace the 3 duplicate structs with:
  - `using BackendBufferDesc = Buffer::Descriptor;`
  - `using BackendImageDesc = Image::Descriptor;`
  - `using BackendSamplerDesc = Sampler::Descriptor;`
  This preserves 100% source compatibility for all `Backend*Desc` callers while deleting all 4 boilerplate converters in `RhiRenderBackendBase.cpp` and making `Image::Descriptor` / `BackendImageDesc` the exact same type!
- **`RenderBackendInit` slimming**: Remove the 11 dead pre-multi-context fields (`inflightFrames`, `maxRecordingsPerSlot`, `resourceDescriptors`, `samplerDescriptors`, `descriptorSets`, `renderTargets`, `uploadPageBytes`, `maxUploadBytes`, `trackedResources`, `trackedImageSubresources`, `gpuProfiling`), keeping only the 9 live device-level fields (`transientAliasingMode`, `maxFrameContexts`, `uploadQueuePolicy`, `deviceUploadRingBytes`, `persistentBindingGroupDescriptors`, `persistentSamplerTableDescriptors`, `forceDisableBindless`, `forceDisableDepthStencilResolve`, `forceDisableResidencySet`). Remove duplicate `initInfo` members in `VulkanRenderBackend::State` & `D3D12RenderBackend::State` (use `GetInitInfo()`), and apply `forceDisable*` overrides strictly once in `RhiRenderBackendBase::InitBase` (backends inspect `GetInitInfo().forceDisable*` only where native heap/residency-set creation itself must be skipped during `InitBackend`, without re-mutating `BackendCapabilities` redundantly).
- **`UnregisterBindless` lifting**: Implement `RhiRenderBackendBase::UnregisterBindless` via `OnBeginRetireBindless(BindlessHandle)` → `CaptureRetireSet()` → `EnqueueRetire(OnFinishRetireBindless)` so Vulkan, DX12, and Metal drop 3 copy-pasted retire overrides.
- **Internal upload page & upload telemetry lifting**: Expose `RhiRenderBackendBase::IsInternalUploadPage(BufferHandle) const noexcept` directly from lock-free `PagedHandleTable`; delete duplicate `internalUploadPages` `shared_mutex` + `unordered_set` in Vulkan & DX12. Track `uploadPayloadBytes`/`uploadCopyBytes` directly in `RhiFrameContextBase::AllocateFrameUpload` and remove the 3 identical backend overrides.
- **`VulkanFramebufferCache` → `FrameObjectCache`**: Add `template <class Pred> void EraseIf(Pred &&pred)` (evicting matching entries under exclusive lock and returning/destroying evicted values outside the lock) to `FrameObjectCache`, replace `VulkanFramebufferCache.{h,cpp}` (308 LOC) with a thin `FrameObjectCache` instantiation in `VulkanDevice`, preserving synchronous framebuffer invalidation in `~VulkanImage()`.
- **Backend-specific slot isolation & Vulkan driver cleanup**: Move `AllocatePlanCommand`/pool into `MetalFrameContext` and tight-copy `scratchBuffer` into `D3D12FrameContext`; delete `VkDescriptorUpdateTemplate` creation/destruction in `VulkanShader` and dead `VulkanBindingPlan` fields; fix `VulkanShader::specialization` shadowing; extract shared `RecordVulkanQfotAcquires` helper; eliminate duplicate teardown blocks in `~VulkanFrameContext`/`~D3D12FrameContext` and redundant `PollParallelBatch` resets in `D3D12FrameContext`; inline trivial `VulkanRenderPassApi` 1-liners; remove dead types/enums/helpers.

## Risks / Trade-offs

- **[Risk] Legacy RHI unit tests (`BarrierTest`, `BarrierInferTest`, `EncoderTest`, `SubmitTest`, `SyncTest`, `ShaderParameterTransactionTest`, `VulkanBindingPlanTest`, `FrameAllocationTest`, `BackendCommonTest`) directly test retired Direct-Mode APIs** → **Mitigation**: Retire tests covering deleted Direct-Mode APIs only where superseded by existing graph-driven tests (`Stage1BackendContractCpuTest`, `Stage1GpuBackendNativeTest`, `Aurora.RHITest`), and convert live contract tests (`SubmitTest`→`TrySubmit`, `SyncTest`→`TryReset`/`Query`, `AuroraTestHelper`→`TryInit`, `ShaderParameterTransactionTest`→reflection+table ctor, `FrameAllocationTest`→`IFrameContext` allocation) so zero valid behavioral coverage is lost.
- **[Risk] Moving `MockRenderBackend` out of `Aurora.FrameBackend.Static` can break CMake link order on one of the 6 CI platforms (Linux/macOS/Android/iOS/Windows)** → **Mitigation**: Audit every file including `MockRenderBackend.h` across all `CMakeLists.txt` files and verify with `test_aurora_configuration.py` + full Windows/CI matrix.
- **[Risk] Metal native readback encoding (`OnRecordReadbacks`) must build cleanly on macOS arm64/x86_64 and iOS without breaking Objective-C++ ARC/bridging** → **Mitigation**: Carefully mirror existing `MetalFrameCompiler.mm` `MTLBlitCommandEncoder` idioms (`__bridge id<MTLCommandBuffer>`, `copyFromBuffer:`, `copyFromTexture:...toBuffer:`, `endEncoding`, `NotifyEncoderBegin/End`), audit every Metal file thoroughly, and verify on GitHub Actions macOS arm64 + x86_64 + iOS CI.
- **[Risk] Removing `RenderBackendInit` obsolete fields breaks struct initializers in tests and `RendererRuntime.cpp`** → **Mitigation**: Grep every occurrence of `RenderBackendInit` across `engine/` and `plugins/` and update cleanly; keep strict validation of all 9 live fields (rejecting zero values on `maxFrameContexts`, `deviceUploadRingBytes`, `persistentBindingGroupDescriptors`, `persistentSamplerTableDescriptors`, and out-of-range `transientAliasingMode`/`uploadQueuePolicy`).

## Exact Public & Internal API Contract

All blind tests and production implementations share these exact signatures in `namespace sky::aurora`:

1. **Single-Pass Analysis Instrumentation** (`engine/aurora/rhi/interface/include/aurora/rdg/FrozenFrameGraph.h`):
   - `uint64_t GetAnalyzeFrameGraphInvocationCount() noexcept;` — returns a monotonically increasing process-wide relaxed atomic counter incremented once on each `AnalyzeFrameGraph` entry.
2. **Unified `TimelineRingAllocator`** (`engine/aurora/rhi/common/TimelineRingAllocator.h`):
   - `struct TimelineRingAllocation { uint64_t offset = 0; uint64_t size = 0; uint64_t endOffset = 0; };`
   - `class TimelineRingAllocator final`:
     - `void Init(uint64_t capacityBytes) noexcept;`
     - `void Reset() noexcept;`
     - `[[nodiscard]] bool TryAllocate(uint64_t size, uint64_t alignment, TimelineRingAllocation &out) noexcept;` (requires `capacity > 0`, `size > 0`, `size <= capacity`, `alignment > 0` and power-of-two; wraps to offset 0 when tail space is insufficient and `[0, size)` does not overlap `tail`; updates `highWaterBytes`; leaves `out` unchanged on failure)
     - `void Commit(uint64_t endOffset, uint64_t ticket) noexcept;` (records FIFO `{endOffset, ticket}`)
     - `void Reclaim(uint64_t completedTicket) noexcept;` (pops all FIFO entries with `entry.ticket <= completedTicket`, advances `tail`, and resets `head = tail = 0` when empty)
     - `[[nodiscard]] uint64_t Capacity() const noexcept;`
     - `[[nodiscard]] uint64_t UsedBytes() const noexcept;`
     - `[[nodiscard]] uint64_t HighWaterBytes() const noexcept;`
     - `[[nodiscard]] bool Empty() const noexcept;`
3. **`FrameObjectCache::EraseIf`** (`engine/aurora/rhi/common/FrameObjectCache.h`):
   - `template <class Pred> size_t EraseIf(Pred &&pred)` — holds exclusive `std::unique_lock`, splices all entries where `pred(const Key &, const Value &)` returns `true` out of `entries` (removing their keys from `index`), releases lock, destroys spliced entries **outside the lock**, and returns evicted count (incrementing `evictions` by that count).
4. **Unified Descriptor Aliases**:
   - `Buffer::Descriptor` (`Buffer.h`) and `Image::Descriptor` (`Image.h`) carry unconditional `const char *debugName = nullptr;` (replacing `#if SKY_ENABLE_RESOURCE_NAME const char *name = nullptr;`).
   - `Sampler::Descriptor` (`Sampler.h`) defines `bool operator==(const Descriptor &) const = default;`.
   - `BackendTypes.h` defines `using BackendBufferDesc = Buffer::Descriptor;`, `using BackendImageDesc = Image::Descriptor;`, `using BackendSamplerDesc = Sampler::Descriptor;`.
5. **Slimmed `RenderBackendInit`** (`BackendTypes.h`):
   - Exactly 9 fields: `transientAliasingMode`, `maxFrameContexts`, `uploadQueuePolicy`, `deviceUploadRingBytes`, `persistentBindingGroupDescriptors`, `persistentSamplerTableDescriptors`, `forceDisableBindless`, `forceDisableDepthStencilResolve`, `forceDisableResidencySet`.
6. **Common Base Hooks**:
   - `RhiRenderBackendBase::IsInternalUploadPage(BufferHandle handle) const noexcept` (public read-only query over lock-free `PagedHandleTable`).
   - `RhiRenderBackendBase::OnBeginRetireBindless(BindlessHandle)` / `OnFinishRetireBindless(BindlessHandle)`.
   - `RhiFrameContextBase::OnCompileGraph(BackendFrameSlot slot, std::shared_ptr<const FrozenFrameGraph> graph, const ResolvedFrameGraphHandles &resolved, const FrameGraphAnalysis &analysis)`.
   - `RhiFrameContextBase::PreparedReadbackCopy` + `OnRecordReadbacks(uint32_t slotIndex, std::span<const PreparedReadbackCopy> copies, CommandBufferPtr &outCommandBuffer, std::vector<RefObject *> &extraPins)`.
7. **Test-Only Mock Target**:
   - `Aurora.FrameBackend.Mock.Static` (defined under `if (SKY_BUILD_TEST)` in `engine/aurora/rhi/common/CMakeLists.txt`, owning `MockRenderBackend.{h,cpp}`, linking `PUBLIC Aurora.FrameBackend.Static`).

