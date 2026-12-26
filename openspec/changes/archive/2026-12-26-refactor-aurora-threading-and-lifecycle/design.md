## Context

Aurora's Graph-driven execution backend (`Aurora.RHI.Interface`, `Aurora.FrameBackend.Static`, `Aurora.Vulkan`, `Aurora.DX12`, `Aurora.Metal`) and foundation renderer (`Aurora.Core.Static`, `Aurora.Pipeline.Static`, `Aurora.Adaptor.Static`) currently collapse Device-scope state and Frame-stream-scope state inside a single `RhiRenderBackendBase` protected by coarse mutexes (`frameMutex`, `resourceMutex`, `wakeupMutex`) and a single shared submission serial counter. This causes two confirmed P0 bugs (cross-queue `max()` serial watermark advancing past in-flight graphics frames; `SceneGiRenderer` leaking host buffers every frame for moving objects), multiple P1/P2 correctness and performance issues (per-frame `PreparedFrame` deep copies, double upload copies, per-batch staging and command-pool creation, `WorkerThreadAffinity` ABA, encoding-in-flight retirement gaps, missing non-bindless texture recovery, Metal present rollback and upload failure stalls, O(all) `PinActiveFrameResources`, per-frame GI `TriangleMesh` rebuilds), and Android Vulkan 1.1 compatibility blockers (hard requirements on timeline semaphores, synchronization2, and renderPass2).

## Goals / Non-Goals

**Goals:**
- Separate thread-safe Device-scope `IRenderBackend` from single-owner, lock-free, long-lived Frame-stream-scope `IFrameContext` (leased via `Attach()`/`Detach()`).
- Eliminate coarse `frameMutex`/`resourceMutex`/`wakeupMutex` in favor of lock-free generational handle lookup, `shared_mutex` device caches with out-of-lock compilation, and a strict acyclic submit lock order (`uploadSubmitMutex` -> queue submit lock -> `qfotListMutex`).
- Replace global serial watermarks with per-timeline `SyncPoint` (`BeginSlot`-assigned monotonic `allocated` with CPU-side `Discard` advancement) and multi-timeline `RetireSet` / `ResourceLastUse`.
- Route uploads through a two-tier decision (physical CopyQueue existence x `UploadQueuePolicy` x batch hard constraints) over a single device-level persistent upload ring and unified `uploadTimeline`.
- Provide zero-RTTI `RenderWorkerContext`/`RenderWorkerPool` in `Aurora.RHI.Interface` (zero edits to `Core::ThreadContext`) driving per-slot `ParallelLane`s indexed by stable `workerIndex`.
- Deliver steady-state zero-native-allocation reuse (persistent rings, 3-region descriptors with cross-frame `BindingGroupCache`, pooled `FrozenFrameGraph` with custom `shared_ptr` deleter, zero-copy `PreparedFrame`, lazy cached GI geometry snapshots, Metal `MTLResidencySet`/`MTLHeap`, Metal `MTLSharedEventListener`).
- Enable cross-renderer 1-writer/N-reader resource sharing via versioned `ISharedImage`/`ISharedBuffer`.
- Lower minimum Vulkan requirement to Vulkan 1.1 via capability probing and exit translation (`VulkanSync`, `VulkanRenderPassApi`, simulated fence+binary-semaphore timeline) and align DX12/Metal capability probing (`depthStencilResolve`, Metal 3 Bindless, Metal residency, desktop force-downgrade test switches).
- Close all confirmed P0/P1/P2 findings from the third-round strict review inside PR #145.

**Non-Goals:**
- Software shader fallback for MSAA depth/stencil resolve (report `BackendCapabilities::supportsDepthStencilResolve`, fail compile with `UNSUPPORTED`, preserve extension seam in `RenderPassPlanner` only).
- Moving descriptor writes from `Compile` into parallel `Encode` workers in Phase 1 (deferred until `BindingGroupCache` hit rates are measured).
- Cross-frame compiled-plan cache and on-disk PSO binary cache in Phase 1 (deferred to Phase 2 after steady-state `compileMs` measurement).
- Cross-frame recorded command buffer / bundle caching, DX12 Enhanced Barriers / D3D12 RenderPass API, or descriptor-heap + tile-local-read coexistence.
- Modifying `Core::ThreadContext` or altering L0–L5 module layering boundaries.

## Decisions

1. **Device (`IRenderBackend`) vs Frame Stream (`IFrameContext`) split**:
   - *Choice*: Restore a per-producer `IFrameContext` leased from host/pool via `Attach()`/`Detach()`, keeping `IRenderBackend` thread-safe for arbitrary callers while `IFrameContext` is single-owner and lock-free internally.
   - *Alternative rejected*: Patching the monolithic singleton `RhiRenderBackendBase` with `WakeupGate`, 4-level lock hierarchies, `SlotPhase::COMPILING`, and `sessionMutex`. That approach treats symptoms while keeping per-producer state coupled behind global locks.
2. **Timeline values allocated at `BeginSlot()` with CPU-side `Discard()` advancement**:
   - *Choice*: Increment `allocated` atomically at `BeginSlot()` so `ExpectedValue(slot)` is exact during `Compose` and `CaptureRetireSet()` simply snapshots `allocated` across all live timelines. On `Discard(slot)` or pre-submit failure, mark the slot discarded and advance CPU `completed` over contiguous discarded values once all earlier submitted slots finish on GPU.
   - *Alternative rejected*: Allocating timeline values at `Submit()` and estimating `submitted + pendingBegun`. That leaves `LastUse` stamps stuck forever if a context discards a frame and goes idle.
3. **Upload Queue Routing (`UploadQueuePolicy`) & Acyclic Lock Order**:
   - *Choice*: Separate physical CopyQueue capability from queue selection (`AUTO`/`PREFER_COPY`/`FORCE_GRAPHICS`) and batch constraints (Vulkan `preserveContents`, DX12 images). Use one device upload ring, one logical `uploadTimeline`, per-queue-family pooled command buffers, and lock DAG `uploadSubmitMutex` -> (`copyQueueMutex` | `graphicsQueueMutex`) -> `qfotListMutex`. Graphics `FrameContext::Submit` never acquires `uploadSubmitMutex`.
   - *Alternative rejected*: Always targeting `TRANSFER` queue or holding a single global queue lock across staging memcpy and recording.
4. **Zero-RTTI `RenderWorkerPool::Wrap` without modifying `Core::ThreadContext`**:
   - *Choice*: Place `RenderWorkerContext : ThreadContext` and `RenderWorkerPool` in `Aurora.RHI.Interface`. `RenderWorkerPool::Wrap(ThreadPool&, generation, span<RenderWorkerContext* const>)` verifies pointer identity `pool.GetContext(i) == static_cast<const ThreadContext*>(contexts[i])` for all `i`, guaranteeing safe `static_cast<RenderWorkerContext&>` in worker tasks with zero `dynamic_cast`.
   - *Alternative rejected*: Modifying Core's `ThreadContext` or using `dynamic_cast` / `WorkerThreadAffinity` hash maps.
5. **Pooled `FrozenFrameGraph` via custom `shared_ptr` deleter**:
   - *Choice*: Borrow `FrozenFrameGraph` instances from a context-owned freelist and return them via a custom `std::shared_ptr` deleter (`ClearKeepingCapacity()`) when the final reference drops.
   - *Alternative rejected*: Backing `FrozenFrameGraph` directly in a per-slot arena reset on `BeginSlot`, which would risk UAF if any receipt or test holds a `shared_ptr<const FrozenFrameGraph>` beyond one slot.
6. **Versioned 1-Writer/N-Reader `ISharedImage` / `ISharedBuffer`**:
   - *Choice*: Device-scoped ring of K=2..4 immutable-spec resources with atomic publish after `Submit`, lock-free `ImportLatest()` (returning `std::nullopt` before first publish), multi-timeline consumer `LastUse`, Metal tracked storage, and resize by creating a new shared object while retiring the old via combined `RetireSet`.
   - *Alternative rejected*: Allowing mutable cross-context tracked state on `IRenderBackend`.
7. **Vulkan 1.1 Capability Probing & Superset Exit Translation + DX12/Metal Alignment**:
   - *Choice*: Keep internal compiler representations as supersets (`VkDependencyInfo` sync2, `VkRenderPassCreateInfo2` RP2) and translate once at compile/cache-miss time through `VulkanSync` and `VulkanRenderPassApi` (collecting input-attachment aspects into Vulkan 1.1 core `VkRenderPassInputAttachmentAspectCreateInfo`). Simulate timeline semaphores with per-submit pooled `VkFence` + pooled binary semaphores (skipping semaphores on single-queue mobile GPUs, draining idle pending semaphores before wait/cap). Unify `BackendCapabilities::supportsDepthStencilResolve`, fix Metal Bindless `MTLGPUFamilyMetal3 + Tier2` and Metal depth-resolve `Apple3/Mac2` probes, and expose desktop force-downgrade toggles on all three backends.
   - *Alternative rejected*: Dropping Android Vulkan 1.1 devices or maintaining duplicate parallel compiler pipelines for sync1/RP1.

## Risks / Trade-offs

- **Large interface cutover (`IRenderBackend` -> `IFrameContext`)**: Touches `FrameOrchestrator`, three native backends, `MockRenderBackend`, and test suites -> Execute incrementally in work packages (WP-1 Device -> WP-2 FrameContext -> WP-3 ParallelLane -> WP-D Descriptors -> WP-4/WP-P/WP-S L2 -> WP-5 Features -> WP-6 Mock/Verification) under strict Blind Test Author / Implementer separation.
- **FrameContext count cap**: Partitioning Region 3 transient descriptor storage per context imposes a configurable `maxFrameContexts` cap (default 4) -> Return explicit `FrameErrorCode::OUT_OF_MEMORY` when exceeded; short-lived producers (thumbnails/previews) lease contexts from a host pool via `Attach()`/`Detach()`.
- **Non-timeline Vulkan binary semaphore lifecycle**: Unconsumed signaled binary semaphores if no graphics frame submits after async CopyQueue uploads -> Skip semaphores on single-queue devices; on multi-queue devices drain via a tiny wait-only graphics submit when backlog exceeds cap or on `WaitIdle()`/shutdown.
- **Sync1 stage-mask union conservatism**: Merging barrier stage masks per `VkDependencyInfo` is slightly more conservative than per-barrier sync2 -> Guaranteed spec-correct and zero runtime overhead (cached at compile time); can be split by `(src, dst)` pairs later only if profiling shows stalls.

## Migration Plan

1. **WP-0**: Author and validate OpenSpec change (`openspec validate --all --strict`).
2. **WP-1 + WP-T**: Implement device-scope `TimelineRegistry`, `RetireSet`, lock-free handle tables, `shared_mutex` caches, `UploadQueuePolicy` + device upload ring + acyclic submit locks, Vulkan 1.1 capability tiering (`VulkanSync`, `VulkanRenderPassApi`, simulated timeline), DX12/Metal capability alignment & force-downgrade toggles.
3. **WP-2 + WP-3 + WP-D**: Implement `IFrameContext` + `RhiFrameContextBase` + `{Vulkan,D3D12,Metal}FrameContext` (`Attach`/`Detach`, persistent rings, readback/present fixes, Metal `MTLSharedEventListener`), `RenderWorkerContext`/`RenderWorkerPool`/`ParallelLane`, 3-region descriptors + `BindingGroupCache` + bounded Sampler LRU + Vulkan pool split + Metal residency tiering.
4. **WP-4 + WP-P + WP-S**: Wire `FrameOrchestrator` to leased `IFrameContext`, zero-copy `PreparedFrame`, pooled `FrozenFrameGraph`, compose-time `ResourceLastUse`, `nextQueuedRevision`, `ApplyResourceOps` isolation (P1-11), lazy cached GI geometry snapshots, `MeshSlot::boundsVersion`, non-bindless texture recovery, `ISharedImage`/`ISharedBuffer` + cross-renderer `ViewOutputRef`.
5. **WP-5**: Add `FramePersistentBuffer`, fix `SceneGiRenderer` leak + audit 4 remaining `CreatePersistentBuffer` sites + growable buffers, fix Terrain/Vegetation unbind & `prepared->views` pruning, Vegetation GPU-Cull partial-failure latch, Particle atomic white texture, Weather `mode` check, `RenderHostDriver::ObserveEvent`, unified `IsDeviceLostError()`.
6. **WP-6**: Split `MockRenderBackend` + `MockFrameContext`, run all unit, concurrency, steady-state allocation, capability-tier, and 10 native RTX 3080 GPU suites + `SandboxEditor` smoke test, run independent pure-diff adversarial review, rebase onto `origin/main`, and present commit + archive plan for user confirmation.

## Open Questions

None; all scope, threading, upload queue routing, cross-renderer sharing, and capability tiering decisions were approved by the user prior to WP-0.
