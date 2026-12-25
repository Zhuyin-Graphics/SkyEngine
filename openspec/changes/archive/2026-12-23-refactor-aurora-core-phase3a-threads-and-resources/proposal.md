# Change: Refactor Aurora Core Phase 3A — 3-Thread Domains, Multi-Threaded RenderResourceManager & Typed Snapshots

## Why

With Layer 1 (`IRenderBackend`, `MockRenderBackend`, `SerialRetirementQueue`, unified Vulkan/DX12/Metal FrameGraph compilers, `+Y up` viewport, and cross-backend push constants) complete in Phase 2A/2B, Layer 2 (`engine/aurora/core`) still has four structural bottlenecks blocking multi-frame overlap and clean resource scaling:

1. **Fragmented private thread pools & busy polling**: `ScenePrepareScheduler` and `DeviceFrameContext` each spin up isolated `ThreadPool`s while `CpuRenderCoordinator` wakes every 1ms even when idle, and long-latency CPU decode / material packing / shader compilation lack a dedicated background domain isolated from frame-critical Prepare/Encode workers.
2. **Parallel shadow maps & single-threaded resource caching**: Resource state is duplicated across `ResourceCatalog`, `ResourceUploader`, and `RendererRuntime`'s parallel `std::map`s without generational `PagedSlotMap` storage, `MaterialTemplate`/`MaterialInstance` separation, built-in fallback textures, three-tier memory budgets, O(1) LRU eviction, or targeted atomic hot-reload backed by `SerialRetirementQueue`.
3. **O(N^2) scene freeze & byte-stream prepare round-trips**: `CpuSceneStore::Freeze()` deduplicates `skinning` and `instances` with linear `std::find`, and `PreparedScene` serializes every `PreparedDrawPacket` and `PreparedPointLight` through `PrepareProducts` byte buffers via `memcpy` only to unpack them immediately on the Coordinator.
4. **Untyped byte-blob extension payloads**: `FrameExtensionPayload` forces every render extension to serialize and deserialize raw byte buffers with magic tags instead of passing immutable typed snapshots.

## What Changes

- **3-Thread-Domain `RenderThreadSystem` (`Aurora.Core.Static` linking `Aurora.FrameBackend.Static`)**:
  - Introduce `RenderThreadSystem` built on `sky::ThreadPool` owning `RenderFramePool` (short-latency frame Prepare & Encode with `FrameWorkerContext` and decoupled `PrepareArena[2]`) and `RenderBackgroundPool` (long-latency CPU decode, `MaterialParamBlob` packing, hot-reload prep, and readback post-processing with `BackgroundWorkerContext`).
  - Add `CoordinatorWakeBit` bitmask wakeup primitive (`0` idle wakeups/sec when no work is in flight) and MPSC `AsyncCompletionQueue` auto-waking the Coordinator.
  - Allow `ScenePrepareScheduler` to borrow an external `ThreadPool*` from `RenderThreadSystem::FramePool()` so the runtime shares one frame worker pool.
- **Typed Immutable `ISceneExtensionSnapshot` (`Aurora.Renderer.Interface`)**:
  - Add `ISceneExtensionSnapshot.h` with cross-DLL-safe compile-time `SceneExtensionTypeId` (64-bit FNV-1a, zero `dynamic_cast`), CRTP helper `SceneExtensionSnapshotBase`, and `FindExtensionSnapshot<T>` / `CastExtensionSnapshot<T>`, wired as an optional immutable `std::shared_ptr<const ISceneExtensionSnapshot> snapshot` on `FrameExtensionPayload`.
- **Multi-Threaded 6-SlotMap `RenderResourceManager` (`Aurora.Renderer.Interface` + `Aurora.Core.Static`)**:
  - Add `RenderResourceHandles.h` defining 6 generation-qualified value handles (`MeshResHandle`, `TextureResHandle`, `MaterialTemplateResHandle`, `MaterialInstanceResHandle`, `BufferResHandle`, `ImageResHandle`), Host-side `ResourceHandleAllocator`, `ResidencyState`, `FallbackTextureKind`, `MaterialParamBlob`, and 3-tier budget/telemetry types.
  - Implement `PagedSlotMap<Tag, Entry>` (fixed 1024-slot pages guaranteeing pointer stability across growth) and multi-threaded `RenderResourceManager` over `IRenderBackend` + `RenderThreadSystem` + `SerialRetirementQueue`:
    - 6 `PagedSlotMap`s with built-in 1x1 fallback textures (`White`, `Black`, `FlatNormal`, `ErrorChecker`), `MaterialTemplate` / `MaterialInstance` split, parallel `RenderBackgroundPool` decode & `MaterialParamBlob` packing, strict frame-boundary Coordinator merge (lock-free concurrent Prepare reads), targeted atomic hot-reload (`R -> R+1` preserving handles, incrementing `bindingVersion`, serial-retiring prior GPU handles), 3-tier explicit budgets, O(1) intrusive doubly-linked LRU eviction, first-class persistent `BufferResHandle`/`ImageResHandle`, and deterministic `OnDeviceLost`/`Shutdown` cleanup.
- **O(N) Scene Freeze & Zero-Copy Chunked `PreparedScene`**:
  - Replace O(N^2) `std::find` in `CpuSceneStore::Freeze()` with O(N) hash-set deduplication.
  - Replace per-draw/per-light byte-stream `PrepareProducts` serialization in `PreparedScene` with typed per-chunk buckets merged strictly in ascending `chunkIndex` order, eliminating unnecessary `memcpy` and intermediate buffer allocations.
- **Headless `MockRenderBackend` Concurrency Stress Tests**:
  - Add comprehensive CPU multi-threaded tests in `Aurora.Renderer.ResourceTest` and `Aurora.Renderer.ContractTest` validating `RenderThreadSystem`, `ISceneExtensionSnapshot`, `PagedSlotMap` stability, `RenderResourceManager` multi-threaded decode/hot-reload/fallback/budget/LRU/serial-retirement/device-lost cleanup, and deterministic `PreparedScene` chunk merging.

## Impact

- Affected specs: `aurora-renderer`
- Affected code:
  - `engine/aurora/core/CMakeLists.txt` (`Aurora.Core.Static` links `Aurora.FrameBackend.Static`)
  - `engine/aurora/core/include/aurora/renderer/` (`ISceneExtensionSnapshot.h`, `RenderResourceHandles.h`, `RenderCommands.h`)
  - `engine/aurora/core/src/renderer/` (`RenderThreadSystem.{h,cpp}`, `resource/PagedSlotMap.h`, `resource/RenderResourceManager.{h,cpp}`, `prepare/ScenePrepareScheduler.{h,cpp}`, `prepare/PreparedScene.{h,cpp}`, `scene/CpuSceneStore.cpp`)
  - `engine/aurora/core/test/renderer/` (`CMakeLists.txt`, `RendererContractTest.cpp`, `RenderThreadSystemTest.cpp`, `RenderResourceManagerTest.cpp`, `PreparedSceneTest.cpp`)
- Phase 3B compatibility boundary: Existing `RendererRuntime`, `CpuRenderCoordinator`, `ResourceCatalog`, and `ResourceUploader` remain intact in Phase 3A so all existing CPU and GPU suites remain green while Phase 3B decomposes `RendererRuntime` into `RenderDeviceSession`, `FrameGraphSession`, and `FrameOrchestrator`.
