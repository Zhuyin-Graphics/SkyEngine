## 1. OpenSpec & Architecture Alignment
- [x] 1.1 Audit `RendererRuntime.cpp`, `CpuRenderCoordinator.cpp`, `FramePacketQueue.cpp`, `FrameGraphBuilder.cpp`, and `RendererRuntimeCpuContractTest.cpp`
- [x] 1.2 Validate `refactor-aurora-core-phase3b-orchestrator-and-session` OpenSpec artifacts via `openspec validate`

## 2. O(1) Idempotent Import & Zero-Idle-Poll Coordinator Wakeup
- [x] 2.1 Replace O(N) linear scan in `FrameGraphBuilder::Import` with O(1) hash maps cleared on `Reset()`
- [x] 2.2 Add `FramePacketQueue::WaitPopOrWake()` and `CpuCoordinatorRuntime::HasInFlightWork()` so `CpuRenderCoordinator` sleeps indefinitely when idle (0 wakeups/sec)

## 3. Extract `RenderDeviceSession` & `FrameGraphSession`
- [x] 3.1 Create `RuntimeShared.h` with shared private runtime structures (`FrameCpuTelemetry`, `RuntimeEvents`, `RuntimeOutput`, `PreparedRenderFrame`, `EncodingFrame`, `SubmittedFrame`, `FrameGraphWork`)
- [x] 3.2 Create `RenderDeviceSession.{h,cpp}` owning `Instance::DeviceSession`, `DeviceFrameContext`, `FrameScheduler`, `FrameSamplerCache`, outputs, and runtime switches
- [x] 3.3 Create `FrameGraphSession.{h,cpp}` owning single-frame graph construction, feature pass building, readback scheduling, and dispatch

## 4. Implement `FrameOrchestrator` & Thin `RendererRuntime.cpp`
- [x] 4.1 Create `FrameOrchestrator.{h,cpp}` with `RuntimeFrameOrchestrator` (strict FIFO submit, `HasInFlightWork()`, `SerialRetirementQueue`, CV-driven shutdown) and `BackendFrameOrchestrator` (event-driven `IRenderBackend` Reactor with `Prepare(N+1) || Encode(N)` overlap, decoupled `PrepareArena[2]`, backpressure, cancel, resize/minimize, readback, `DEVICE_LOST`, and zero-leak shutdown)
- [x] 4.2 Slim `RendererRuntime.cpp` to ~150L `IRenderer` host facade with unconditional `PollEvents` completion draining and Coordinator wakeup on runtime toggles

## 5. Headless `MockRenderBackend` End-to-End Orchestrator Stress Tests
- [x] 5.1 Add `FrameOrchestratorTest.cpp` in `Aurora.Renderer.ResourceTest` verifying zero idle wakeups, `Prepare(N+1) || Encode(N)` overlap + ascending submission, backpressure `BUSY` retention, cancel, zero-extent minimize + offscreen readback, `DEVICE_LOST`, zero-leak shutdown, and `PollEvents` non-starvation

## 6. Full Verification & Confirmation Gate
- [x] 6.1 Run `openspec validate`, `test_cmake_source_ownership.py`, and ASCII/coding-rule checks on all touched files
- [x] 6.2 Reconfigure CMake, build all affected targets, and run all CPU and GPU test suites (`Aurora.Renderer.GpuSubmissionTest` 0 failures)
- [x] 6.3 Present verification summary, archive readiness, and proposed commit message + file list to the user for explicit confirmation before archiving or committing
