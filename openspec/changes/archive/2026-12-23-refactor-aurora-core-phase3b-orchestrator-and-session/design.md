# Design: Aurora Core Phase 3B — RenderDeviceSession, FrameGraphSession & Event-Driven FrameOrchestrator

## Context

This change executes **Phase 3B**, completing Phase 3 of the approved Aurora rendering core reorganization (`aurora_render_core_design.md`). Phase 3A delivered `RenderThreadSystem` (3 thread domains), multi-threaded 6-`PagedSlotMap` `RenderResourceManager`, typed `ISceneExtensionSnapshot`, O(N) `CpuSceneStore::Freeze()`, and zero-copy chunked `PreparedScene`. Phase 3B breaks apart the 1,718-line `RendererRuntime.cpp` monolith into cleanly owned modules (`RenderDeviceSession`, `FrameGraphSession`, `FrameOrchestrator`, and a ~150-line `RendererRuntime.cpp`), eliminates idle 1ms polling and `PollEvents` starvation, upgrades `FrameGraphBuilder::Import` to O(1), and validates the full event-driven multi-frame Reactor on `MockRenderBackend`.

## Decisions

### 1. Clean 4-Way Decomposition of `RendererRuntime.cpp` (1,718L -> ~150L)
- **`RuntimeInternalTypes.h`** (or shared private header `RuntimeShared.h` inside `src/renderer/`):
  - Houses lightweight private shared types (`FrameCpuTelemetry`, `RuntimeEvents`, `RuntimeOutput`, `PendingReadback`, `SubmittedFrame`, `EncodingFrame`, `FrameFeatureOwners`, `PreparedRenderFrame`, `FrameGraphWork`, `ResourceKey`, `MapFrameError`) used across `RenderDeviceSession`, `FrameGraphSession`, `FrameOrchestrator`, and `RendererRuntime`.
- **`RenderDeviceSession.{h,cpp}`**:
  - Sole owner of `Instance::DeviceSession`, `Device*`, `DeviceFrameContext`, `FrameScheduler`, `FrameSamplerCache`, `outputs`, `failedOutputs`, `closing`, and `closed`.
  - Encapsulates `Initialize`, `UpdateOutput`, `OutputError`, `SnapshotOutputs`, `PumpOutputs`, `SyncRuntimeSwitches`, `RequestCloseOutput`, `OnViewportRetired`, `WaitIdle`, and `Shutdown`.
- **`FrameGraphSession.{h,cpp}`**:
  - Stateless-between-frames builder owning `BuildAndDispatchFrame(...)`, decomposing graph construction into `PrepareFrameFeatures`, `PrepareGraphResources`, `AcquireFrameOutputs`, `ImportResourceImages`, `ImportFrameOutputs`, `BuildFeaturePasses`, `FinalizeFrameOutputs`, `AppendReadbacks`, and `DispatchFrame`.
- **`FrameOrchestrator.{h,cpp}`**:
  - **`RuntimeFrameOrchestrator`**: Implements `CpuCoordinatorRuntime` on top of `RenderDeviceSession` + `FrameGraphSession` + `ResourceCatalog` + `ResourceUploader` + `FrameFeatureRegistry` + `SceneGeometryCache` + `SerialRetirementQueue`.
    - Reports `HasInFlightWork()` accurately so `CpuRenderCoordinator` sleeps indefinitely (`0` wakeups/sec) when idle!
    - Enforces strict FIFO GPU submission order in `SubmitEncodedFrames()` (stops at the first `FramePending` front entry so frame `N+1` can never overtake frame `N`).
    - Uses event-driven `backpressureCv` waiting in `Shutdown()` instead of unconditional `sleep_for(1ms)`.
  - **`BackendFrameOrchestrator`**: Complete event-driven Reactor built directly on `IRenderBackend` (`MockRenderBackend`), `RenderThreadSystem` (Coordinator + `RenderFramePool` + `RenderBackgroundPool`), `RenderResourceManager`, `CpuSceneStore`, `ScenePrepareScheduler(externalPool=&FramePool())`, and `SerialRetirementQueue`:
    - Runs `Prepare(N+1)` asynchronously on `RenderFramePool` using `PrepareArena[parity]` WHILE `Encode(N)` executes on `RenderFramePool` using `FrameSlot` (proving decoupled memory lifetimes and cross-frame overlap!).
    - Submits encoded frames to `IRenderBackend::ExecuteFrame` strictly in ascending `packetSequence` order.
    - Handles `CoordinatorWakeBit` events (`PACKET_ARRIVED`, `PREPARE_DONE`, `ENCODE_DONE`, `GPU_COMPLETED`, `ASYNC_JOB_DONE`, `CONTROL_CHANGED`, `SHUTDOWN`) with `0` idle wakeups/sec when no work is in flight.
    - Supports `TrySubmit` backpressure (preserving caller `unique_ptr<FramePacket>` on `BUSY`), `RequestCancelPrepare()`, native window resize / zero-extent minimize without blocking sibling offscreen views/uploads/readbacks, async `ReadbackRequest` delivery, `DEVICE_LOST` terminal state machine (`STARTING -> RUNNING -> DEVICE_LOST / DRAINING -> STOPPED / FAILED`), and deterministic serial retirement with zero leaked backend handles.
- **Thin `RendererRuntime.cpp` (~150L)**:
  - `RuntimeRenderer` implements `IRenderer` host boundary:
    - `PollEvents()` unconditionally drains completed Coordinator events into `events` (as long as not stopped/terminal-pending) before copying to caller span, fixing the partial-poll `outstanding` starvation bug while preserving `RendererRuntimeCpuContractTest`'s `DrainRuntimeCompletions` priority contract!
    - `SetGpuProfilingEnabled` and `SetTransientAliasingMode` store the desired atomic flag and trigger Coordinator wakeup so changes apply even when idle.

### 2. Zero-Idle-Polling `FramePacketQueue` & `CpuRenderCoordinator`
- Add `FramePacketQueue::WaitPopOrWake()` which waits indefinitely until `closed || woken || count != 0 || packets.empty()`.
- Add `virtual bool HasInFlightWork() const { return true; }` on `CpuCoordinatorRuntime`.
- In `CpuRenderCoordinator::State::Run()`:
  - If `!runtime`: `input->WaitPop()`.
  - If `runtime && !runtime->HasInFlightWork()`: `input->WaitPopOrWake()` (**0 wakeups/sec when idle!**).
  - If `runtime && runtime->HasInFlightWork()`: `input->WaitPopFor(std::chrono::milliseconds(1))` (waking immediately on `Wake()` or new packet, with bounded 1ms fence-poll fallback while GPU work is active).

### 3. O(1) Idempotent `FrameGraphBuilder::Import`
- Add `std::unordered_map<const Buffer *, uint32_t> importedBufferIndex` and `std::unordered_map<const Image *, uint32_t> importedImageIndex` on `FrameGraphBuilder` (cleared on `Reset()`), replacing the O(N) linear scan in `Import(FrameGraphBuffer)` and `Import(FrameGraphImage)` while keeping identical validation checks.

## Risks / Trade-offs

- **Preserving live GPU stability during Phase 3→4 transition**: Keeping `RuntimeFrameOrchestrator` wired to `DeviceFrameContext` while simultaneously delivering and stress-testing `BackendFrameOrchestrator` over `IRenderBackend`/`MockRenderBackend` guarantees 0 regressions across all 966 GPU tests today and provides the exact tested Reactor ready for Phase 4's native `IRenderBackend` cutover.
