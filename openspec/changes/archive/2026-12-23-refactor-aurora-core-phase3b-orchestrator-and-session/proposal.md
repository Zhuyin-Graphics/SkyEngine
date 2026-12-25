# Change: Refactor Aurora Core Phase 3B — RenderDeviceSession, FrameGraphSession & Event-Driven FrameOrchestrator

## Why

Following Phase 3A's 3-thread-domain `RenderThreadSystem`, multi-threaded 6-`PagedSlotMap` `RenderResourceManager`, typed `ISceneExtensionSnapshot`, and zero-copy chunked `PreparedScene`, the live renderer core still suffers from four structural issues in `RendererRuntime.cpp` (1,718L) and `CpuRenderCoordinator.cpp`:

1. **Monolithic 1,718-line `RendererRuntime.cpp`**: Device/SwapChain ownership, runtime toggles, per-frame graph construction, resource upload coordination, feature lifecycle, submission polling, and Host `IRenderer` plumbing are tangled in one anonymous namespace, preventing unit testing without a live GPU.
2. **Idle 1ms busy polling & `PollEvents` starvation**: `CpuRenderCoordinator` calls `WaitPopFor(1ms)` unconditionally even when completely idle (1,000 wakeups/sec), `RendererRuntime::Shutdown` spins with `sleep_for(1ms)`, and `RuntimeRenderer::PollEvents` only drains coordinator completions when `events->events.empty()`, allowing partial event reads to fill `outstanding` and starve `TrySubmit` with `BUSY`.
3. **O(N) linear duplicate import scan**: `FrameGraphBuilder::Import` scans `data.buffers` and `data.images` linearly on every persistent import instead of O(1) hash lookup.
4. **No headless `IRenderBackend` orchestrator stress harness**: The full Reactor state machine (`STARTING -> RUNNING -> DRAINING / DEVICE_LOST -> STOPPED`), cross-frame `Prepare(N+1) || Encode(N)` overlap, backpressure `BUSY` packet retention, cancel, resize/minimize, readback, and serial retirement need deterministic CPU verification over `MockRenderBackend`.

## What Changes

- **Decompose `RendererRuntime.cpp` (1,718L -> ~150L) into focused single-responsibility modules**:
  - `RenderDeviceSession.{h,cpp}`: Owns `Instance::DeviceSession`, `Device*`, `DeviceFrameContext`, `FrameScheduler`, `FrameSamplerCache`, runtime `Output` / SwapChain lifecycle, and atomic `gpuProfiling` / `transientAliasingMode` synchronization.
  - `FrameGraphSession.{h,cpp}`: Owns single-frame graph building (`PrepareFrameFeatures`, `PrepareGraphResources`, `AcquireFrameOutputs`, `ImportResourceImages`, `ImportFrameOutputs`, `BuildFeaturePasses`, `FinalizeFrameOutputs`, `AppendReadbacks`, `DispatchFrame`).
  - `FrameOrchestrator.{h,cpp}`:
    - `RuntimeFrameOrchestrator`: Live Coordinator `CpuCoordinatorRuntime` coordinating `RenderDeviceSession`, `FrameGraphSession`, `ResourceCatalog`, `ResourceUploader`, `FrameFeatureRegistry`, `SceneGeometryCache`, `SerialRetirementQueue`, strict FIFO submission ordering, event-driven `HasInFlightWork()` reporting, and CV-driven shutdown wait.
    - `BackendFrameOrchestrator`: Pure-CPU / `IRenderBackend` event-driven Reactor over `RenderThreadSystem` + `RenderResourceManager` + `CpuSceneStore` + `ScenePrepareScheduler` (borrowing `RenderFramePool`) + `SerialRetirementQueue`, implementing true non-blocking `Prepare(N+1) || Encode(N)` overlap with decoupled `PrepareArena[0..1]`, strict ascending-sequence GPU submission, zero idle wakeups, backpressure `BUSY` packet retention, `RequestCancelPrepare()`, window resize / zero-extent minimize skipping, async offscreen readback delivery, `DEVICE_LOST` terminal state machine, and graceful `DRAINING -> STOPPED` teardown.
  - Thin `RendererRuntime.cpp`: Retains only `RuntimeEvents` and `RuntimeRenderer` (`IRenderer` facade) with unconditional `PollEvents` completion draining (fixing `outstanding` starvation) and Coordinator wakeup on control toggles.
- **Zero-Idle-Polling `FramePacketQueue` & `CpuRenderCoordinator`**:
  - Add `FramePacketQueue::WaitPopOrWake()` and `CpuCoordinatorRuntime::HasInFlightWork() const`.
  - When idle (`!HasInFlightWork()`), `CpuRenderCoordinator` blocks indefinitely on `WaitPopOrWake()` (`0` idle wakeups/sec), waking instantaneously on `TrySubmit`, `Wake()`, or `Close()`.
- **O(1) Idempotent `FrameGraphBuilder::Import`**:
  - Index imported `Buffer*` and `Image*` pointers with hash maps cleared on `Reset()`, keeping exact validation semantics in O(1) time.
- **Headless `MockRenderBackend` End-to-End Orchestrator Concurrency Stress Suite**:
  - Add `FrameOrchestratorTest.cpp` in `Aurora.Renderer.ResourceTest` verifying zero idle wakeups, `Prepare(N+1) || Encode(N)` overlap + ascending submission order, backpressure `BUSY` packet retention, `PollEvents` unconditional drain without starvation, `RequestCancelPrepare`, resize / zero-extent minimize without blocking offscreen views/readbacks, async readbacks, `DEVICE_LOST` state transitions, and zero-leak shutdown (`MockLiveResourceCounts == 0`).

## Impact

- Affected specs: `aurora-renderer`
- Affected code:
  - `engine/aurora/core/src/renderer/` (`RendererRuntime.{h,cpp}`, `RenderDeviceSession.{h,cpp}`, `FrameGraphSession.{h,cpp}`, `FrameOrchestrator.{h,cpp}`)
  - `engine/aurora/core/src/renderer/frame/` (`FramePacketQueue.{h,cpp}`, `CpuRenderCoordinator.{h,cpp}`)
  - `engine/aurora/core/src/renderer/graph/` (`FrameGraphBuilder.{h,cpp}`)
  - `engine/aurora/core/test/renderer/` (`CMakeLists.txt`, `FrameOrchestratorTest.cpp`)
- Compatibility: All public `IRenderer` / `IRendererProvider` APIs, `RendererRuntimeCpuContractTest`, and GPU submission tests remain 100% compatible.
