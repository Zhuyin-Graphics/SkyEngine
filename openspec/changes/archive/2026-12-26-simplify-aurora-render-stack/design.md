## Context

Aurora's v2 threading and lifecycle refactor established clean multi-context timelines, lock-free per-slot parallel lanes, CopyQueue upload routing, and steady-state zero-allocation reuse. A quantitative audit of the resulting stack (591 production files, ~142K LOC) revealed ~15K+ LOC of complexity driven by three non-production burdens:
1. Full device-lost rebuild and `deviceEpoch` tracking across 88 files despite both hosts (`AuroraModule`, `EditorRenderer`) terminating immediately on fatal GPU errors.
2. Legacy dual paths with zero production callers (Direct-Mode RHI, RRM Path-A async callbacks + 2 idle `RenderBackgroundPool` threads, unreachable LRU eviction, legacy `ResolvedResourceBinding` O(N*M) lookup, headless orchestrator fake pipeline, `ISharedImage`/`ISharedBuffer`, `FrameCustomPass`, `SubmitUploadBatch`, `ExecuteFrame`, dead files).
3. Vulkan feature-matrix sprawl (`VK_EXT_descriptor_heap` dual binding backend + Vulkan 1.1 software timeline semaphore + RP1 translation) and RRM multi-frame partial-mip slicing.

## Goals / Non-Goals

**Goals:**
- Reduce Aurora production code by ~15,000+ LOC and Mock code by ~1,550+ LOC while preserving 100% of active runtime, editor, and mobile rendering features.
- Adopt a single fail-fast fatal GPU error model across L1–L4 (return `FrameError`, log, emit `RendererFailure`, transition orchestrator to `FAILED` and stop, drain via `WaitIdle()` in destructors).
- Establish Vulkan 1.2 as the minimum Vulkan baseline (native timeline semaphores + native `vkCreateRenderPass2` + `VkDescriptorSet` + Descriptor Indexing Bindless), removing `VK_EXT_descriptor_heap` and Vulkan 1.1 timeline/RP1 emulation.
- Collapse `RenderResourceManager` to a single host-driven `ApplyResourceOps` pipeline with whole-texture single-batch uploads, and `RenderThreadSystem` to `CoordinatorWakeup` + `RenderFramePool` (zero idle background threads).
- Eliminate the legacy `ResolvedResourceBinding` per-frame linear scan and `versionCache` leak by making handle-based `PreparedDrawItem` the sole scene draw pipeline.

**Non-Goals:**
- Do NOT remove `BackendLifetimeAnchor` (still required to prevent UAF if feature handles outlive backend destruction) or `hostEpoch` in `SceneExtensionSourceContext` (still required for in-process multi-session test resets).
- Do NOT remove `VulkanSync` (sync2-to-sync1 fallback for Vulkan 1.2 devices lacking `VK_KHR_synchronization2`), `VulkanRenderPassScopeEmitter` (mobile TBDR on Vulkan 1.2 without `dynamic_rendering_local_read`), `FrameSubpassChain`, DX12 non-SM6.6 fallback, Metal `MTLResidencySet` tiering, `Prepare || Encode` overlap, `RenderMaterialInstance::Set*` overrides, or `CpuGeometry` / `SceneGiRenderer`.

## Decisions

### 1. Fail-Fast Fatal Error Model & Removal of `deviceEpoch`
- **Handles & Slots**: `BackendHandle<Tag>` holds `{uint32_t index, uint32_t generation}` and `BackendFrameSlot` holds `{uint32_t slot, uint64_t generation}`. Generation already prevents ABA within a backend lifetime, and `Instance::Acquire()` enforces one active `DeviceSession` at a time.
- **2-Way Submission Result**: `FrameSubmitResult = std::variant<SubmissionRejected, SubmissionAccepted>` and `QueueSubmitStatus = {ACCEPTED, REJECTED}`. On native queue submit failure (including `VK_ERROR_DEVICE_LOST` / `DXGI_ERROR_DEVICE_REMOVED`), backends return `SubmissionRejected{FrameError{DEVICE_LOST or SUBMIT_REJECTED, ...}}`. No `QUARANTINED` slot phase or upload-ring quarantine is maintained; teardown invokes `WaitIdle()` before releasing GPU objects.
- **Single Fatal State in Orchestrator**: `OrchestratorState::DEVICE_LOST` and `autoShutdownOnDeviceLost` are removed. Any fatal backend/context error (`DEVICE_LOST` or terminal submit/encode/compile failure) calls a single `FailFatal(seq, err)` path that transitions to `FAILED`, emits `RendererFailure`, rejects further submits, drains pending packets with failure events, and stops the coordinator loop.
- **Direct Context Lifetime**: `IRenderBackend::CreateFrameContext(const FrameContextInit &)` returns an already-active `IFrameContext`. `Attach()`, `Detach()`, `IsAttached()`, and `attachmentGeneration` are deleted; `~IFrameContext()` drains in-flight work (`WaitIdle()`) and releases owned pools and tracked state.
- **Feature Lifecycle**: `IRenderStageContributor::OnDeviceReset()` is removed; all stage contributors clean up solely via `OnRetired()`. Features drop per-`(backend, epoch)` latches (`shaderEpoch`, `gpuCullFailedEpoch`, `sameDevice`) since each renderer session constructs fresh feature instances.

### 2. L1 RHI Simplification & Vulkan 1.2 Floor
- **Remove Legacy Direct-Mode RHI**: Delete `DirectFrameContext`, `RingDirectFrameContext`, `ResourceGroup`, `DescriptorEncoder`, legacy RHI `DescriptorHeap`, `ShaderParameterUpdate`, `StagingBufferAllocator`, `Queue::UploadBuffer`/`UploadImage`, `IDelayReleaseResource`, `GraphicsEncoder`, `ComputeEncoder`, `D3D12BlitHelper`/`D3D12BlitShader.h`, and `MetalBlitHelper`. Retain a minimal `BlitEncoder` exposing only `CopyBuffer`, `CopyBufferToImage`, and `CopyImageToBuffer` (used by `RhiFrameContextBase` readback and `MetalFrameCompiler`).
- **Single Descriptor Binding Path on Vulkan**: Delete `VulkanBindingMode`, `VulkanDescriptorHeapBackend.cpp`, `VulkanDescriptorHeapLayout.h`, and `VulkanBindingBackend.h`. Fold `VkDescriptorSet` binding directly into `VulkanRenderBackend`/`VulkanFrameContext`/`VulkanBindlessTable`/`VulkanPipelineState` (Set 4 Descriptor Indexing Bindless when supported, Region 2 persistent `VkDescriptorPool` with `FREE_DESCRIPTOR_SET_BIT`, Region 3 per-context per-slot pools without `FREE_DESCRIPTOR_SET_BIT`).
- **Vulkan 1.2 Minimum Floor**:
  - Require native `VK_KHR_timeline_semaphore` (Vulkan 1.2 core) and native `vkCreateRenderPass2` (Vulkan 1.2 core) at device creation; fail device init cleanly if absent.
  - Delete simulated `VkFence` timeline waiter threads, binary-semaphore upload staging (`DrainPendingUploadSemaphoresLocked`), and `TranslateRenderPass2To1` in `VulkanRenderPassApi` (retaining `Dynamic Rendering` -> `RenderPass2` negotiation).
  - Retain `VulkanSync` (sync2-to-sync1 translation) and `VulkanConfig::{dynamicRendering, allowSynchronization2, allowDescriptorIndexing, allowDepthStencilResolve, allowDedicatedTransferQueue}`.
- **Trim Redundant RHI APIs**:
  - Remove `ISharedImage`/`ISharedBuffer` (`ISharedResource.h`, `SharedResourceImpl.{h,cpp}`) and `FrameOrchestrator::RegisterSharedViewOutput` (intra-frame `FrameComposer::ResolveViewOutput` remains intact).
  - Remove `FrameCustomPass` / `FrameCustomPassEncoder` from `FrozenFrameGraph`, analyzer, builder, composer, pipeline, and all 3 backends.
  - Remove `IRenderBackend::SubmitUploadBatch` + `StreamingUploadBatch`/`BufferUploadSpan`/`ImageUploadSpan` (callers use `AcquireUploadStaging` + `SubmitUploads`), `IRenderBackend::SetUploadCompletionNotify` (retaining `AddUploadCompletionListener`/`RemoveUploadCompletionListener`), `IFrameContext::ExecuteFrame`, `BackendSlotTable`, `OwnedRenderWorkerPool`, `VulkanRenderBackend::AllocateDescriptorSet`, and `MockRenderBackend`'s legacy single-stream API.

### 3. L2–L4 Core, RRM, Orchestrator & Adaptor Simplification
- **Two-Thread-Domain `RenderThreadSystem`**: Remove `RenderBackgroundPool`, `BackgroundWorkerContext`, `AsyncCompletionQueue`, `SubmitBackgroundJob`, and `CoordinatorWakeBit::ASYNC_JOB_DONE`. `RenderThreadSystem` owns only `CoordinatorWakeup` and `RenderFramePool` (`RenderWorkerPool::Wrap`).
- **Single-Path `RenderResourceManager`**:
  - Remove Path-A async decode/pack callbacks (`RequestTextureLoad/HotReload`, `RequestMeshLoad/HotReload`, `RegisterMaterialTemplate*`, `HotReloadMaterialTemplate`, `RequestMaterialInstancePack`, `ApplyMaterialInstanceBlob`, `On*Decoded/Packed`). All resource lifecycle flows through `RenderResourceHost` -> `ResourceOp` -> `ApplyResourceOps`.
  - Remove unreachable LRU eviction (`IntrusiveLru`, `EvictOverBudget`, `Add/Release*Ref`) and unused RRM persistent `Buffer`/`Image` SlotMaps (`Create/Destroy/Record/FindPersistent*`).
  - Remove multi-frame partial-mip slicing (`ResidencyState::PARTIAL_RESIDENT`, `ResidencyState::LOADING_CPU`, `nextMipCursor`, `minUploadedMip`, `isStagedIntermediate`, `failedStagedImages`, `PruneFailedStagedImage`). Each texture upload admits all mips in a single `SubmitUploads` batch; initial textures publish immediately on submit (relying on backend upload-timeline wait before graphics execution) and roll back to `FAILED` + fallback patching if `QueryUpload` reports `UploadStatus::FAILED`. Hot-reload replacements stay staged until `UploadStatus::COMPLETE`.
  - Remove `RRM::cachedSamplers` (use `FrameSamplerCache` / `IRenderBackend::CreateSampler`), `FindMeshMetadata`, and deduplicate `ValidateSubRegion` and empty-mip texture creation.
- **Handle-Only `PreparedScene` & Single-Encode `FrameOrchestrator`**:
  - Remove `FrameOrchestrator::ResolveSceneResourceBindings` + `versionCache`, `FindResidentMesh`, `FindResidentMaterialKey`, `FindMeshHandleByKey`, `FindMaterialInstanceHandleByKey`, legacy `PreparedScene::{draws, shadowCasters}` + `Bindings`/`Select`/`Compatible`, and the 4 legacy key maps in `CreateSceneGeometryResolverSnapshot` (retaining handle-primary resolution for `SceneGiRenderer`).
  - Remove `FrameOrchestrator`'s headless test path (`allowHeadlessEmptySubmit`, `headlessBuilder`, `headlessSlotBusy`, `onEncodeTask`/`onPrepareTask`, `RequestCancelPrepare`, `RegisterSharedViewOutput`). Collapse `encodingQueue` to `std::unique_ptr<EncodingWork> activeEncode` and `slotBuilders`/`slotComposerScratch` to single instances.
  - Delete dead files `FramePacketQueue.{h,cpp}`, `RenderMeshGeometry.{h,cpp}`, `RenderResourcePayload`/`RenderResourceCpuBytes`, `AssetResourceFeeder::Acquire*` uncompiled-proxy path, `MakeOwnedShaderToken` + dead params in `BackendHandleOwner.h`, `FrameComposer::AddImage` + duplicate import maps, and template `RenderResourceHost`'s 4 copy-pasted RAII proxy classes.

## Risks / Trade-offs

- **No In-Process Device-Lost Recreation**: If a GPU hangs or driver resets, the host shuts down cleanly rather than attempting live GPU resource reconstruction. Acceptable today because neither runtime nor editor implements rebuild, and re-introducing recovery later is cleaner as a full renderer teardown/recreation at the host level rather than per-handle `deviceEpoch` checks.
- **Vulkan 1.2 Floor**: Legacy Android devices capped strictly at Vulkan 1.1 without `VK_KHR_timeline_semaphore` / `VK_KHR_create_renderpass2` are no longer supported (virtually all Android 11+ and 2020+ desktop GPUs support Vulkan 1.2).
- **Single-Batch Texture Uploads**: Textures larger than `maxUploadBytesPerFrame` still upload via the oversized-single-item allowance in one transfer submit instead of multi-frame mip-tail slicing.
- **Test Churn**: Existing unit tests exercising deleted legacy APIs (`DirectFrameContext`, `ResourceGroup`, `VK_EXT_descriptor_heap`, Vulkan 1.1 simulated timeline/RP1, `ISharedImage`, `FrameCustomPass`, `RequestTextureLoad`, `deviceEpoch`, `SubmissionIndeterminate`, headless orchestrator) must be retired or updated to the simplified contracts.

## Migration Plan

1. **Wave 0 (Blind Tests)**: Independent Test Author writes blind verification tests for the simplified contracts into an isolated out-of-workspace directory.
2. **Wave 1 (L1 RHI Interface & Common)**: Simplify `Aurora.RHI.Interface`, `Aurora.FrameBackend.Static`, and `MockRenderBackend` (delete Direct-Mode RHI, `deviceEpoch`, `SubmissionIndeterminate`, `Attach/Detach`, `ISharedResource`, `FrameCustomPass`, `SubmitUploadBatch`, `ExecuteFrame`, `BackendSlotTable`, `OwnedRenderWorkerPool`, Mock legacy single-stream API).
3. **Wave 2 (L1 Backends — Parallel)**: Simplify Vulkan (remove `VK_EXT_descriptor_heap`, Vulkan 1.1 simulated timeline + RP1, Direct-Mode classes, `deviceEpoch`), DX12 (remove Direct-Mode classes + `D3D12BlitHelper`, `deviceEpoch`, `INDETERMINATE`), and Metal (remove Direct-Mode classes + `MetalBlitHelper`, `deviceEpoch`, `INDETERMINATE`).
4. **Wave 3 (L2 Core & RRM)**: Simplify `RenderThreadSystem`, `RenderResourceHost`, `RenderResourceManager`, `FrameOrchestrator`, `FrameComposer`, `PreparedScene`, `BackendHandleOwner`, and delete dead files.
5. **Wave 4 (L3 Pipeline, L4 Adaptor, Sandbox Editor & Features)**: Strip `deviceEpoch`, `OnDeviceReset`, legacy `ResolvedResourceBinding` fallbacks, `RenderResourcePayload`, `AssetResourceFeeder::Acquire*`, and duplicate helpers across Pipeline, Adaptor, Editor, Terrain, Vegetation, Particle, Weather, and Recast.
6. **Wave 5 (Test Migration, Blind TDD Verification, Pure-Diff Review & Full CTest)**: Test Author migrates/retires legacy tests; mount & run blind tests; integrate permanent tests; run pure-diff adversarial review, static coding-rules audit, `ALL_BUILD`, all CPU CTest suites, all RTX 3080 GPU CTest suites, and `SandboxEditor` smoke test.
