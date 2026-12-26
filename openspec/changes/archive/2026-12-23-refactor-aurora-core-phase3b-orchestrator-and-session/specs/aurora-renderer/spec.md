## ADDED Requirements

### Requirement: Modular RenderDeviceSession, FrameGraphSession & Event-Driven FrameOrchestrator

`Aurora.Core.Static` SHALL decompose runtime rendering into focused single-responsibility modules rather than a monolithic `RendererRuntime.cpp`:
- `RenderDeviceSession` SHALL own the native GPU device session, `DeviceFrameContext`, `FrameScheduler`, `FrameSamplerCache`, runtime `Output` / SwapChain lifecycle, and atomic `gpuProfiling` / `transientAliasingMode` switches.
- `FrameGraphSession` SHALL own per-frame graph construction (`PrepareFrameFeatures`, `PrepareGraphResources`, `AcquireFrameOutputs`, resource/output imports, feature pass building, readback attachment, and dispatch), backed by O(1) hash-indexed idempotent `FrameGraphBuilder::Import`.
- `FrameOrchestrator` SHALL provide:
  1. `RuntimeFrameOrchestrator` (coordinating `RenderDeviceSession`, `FrameGraphSession`, `SerialRetirementQueue`, strict FIFO submission order, `HasInFlightWork()` idle reporting so `CpuRenderCoordinator` sleeps with zero idle wakeups via `FramePacketQueue::WaitPopOrWake()`, and event-driven shutdown draining).
  2. `BackendFrameOrchestrator` (an event-driven `IRenderBackend` Reactor over `RenderThreadSystem`, `RenderResourceManager`, `CpuSceneStore`, `ScenePrepareScheduler` borrowing `RenderFramePool`, and `SerialRetirementQueue` supporting non-blocking `Prepare(N+1) || Encode(N)` overlap with decoupled `PrepareArena[2]`, strict ascending-sequence submission, backpressure `BUSY` packet retention, `RequestCancelPrepare()`, zero-extent window skipping without blocking offscreen views/readbacks, async readback delivery, `DEVICE_LOST` state transitions, and zero-leak shutdown).
- `RuntimeRenderer::PollEvents` SHALL drain completed coordinator receipts unconditionally before copying to caller buffers so partial event consumption cannot saturate `outstanding` and starve `TrySubmit`.

#### Scenario: Idle coordinator sleeps with zero wakeups and PollEvents never starves TrySubmit

- **WHEN** a renderer has no in-flight frames or uploads and the host pauses submissions, or when the host polls only one event per call while multiple packets complete
- **THEN** the idle coordinator blocks indefinitely on `WaitPopOrWake()` with zero periodic wakeups, and partial `PollEvents` calls still drain coordinator receipts so subsequent `TrySubmit` calls do not stall with `BUSY`

#### Scenario: BackendFrameOrchestrator overlaps Prepare(N+1) with Encode(N) and handles backpressure, resize, readback, cancel, and DeviceLost deterministically

- **WHEN** `BackendFrameOrchestrator` executes on `MockRenderBackend` under concurrent submissions with backpressure, overlapping `Prepare(N+1)` and `Encode(N)`, a zero-extent minimized window alongside an active offscreen readback viewport, `RequestCancelPrepare()`, and an injected `DEVICE_LOST` followed by `RequestShutdown()`
- **THEN** `BUSY` preserves the caller's `FramePacket` intact, frames submit to `IRenderBackend` in strict ascending sequence order, minimized windows do not block offscreen readbacks, `DEVICE_LOST` transitions cleanly to `STOPPED`, and `MockRenderBackend::GetLiveResourceCounts()` reports zero leaked handles
