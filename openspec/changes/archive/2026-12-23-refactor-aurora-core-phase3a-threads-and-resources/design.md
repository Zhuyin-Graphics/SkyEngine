# Design: Aurora Core Phase 3A — 3-Thread Domains, Multi-Threaded RenderResourceManager & Typed Snapshots

## Context

This change executes **Phase 3A** of the approved Aurora rendering core reorganization (`aurora_render_core_design.md`). Splitting Phase 3 into **Phase 3A** (3-thread-domain foundation, typed snapshots, multi-threaded 6-SlotMap `RenderResourceManager`, O(N) freeze, and zero-copy chunked `PreparedScene`) and **Phase 3B** (decomposing the 1,718L `RendererRuntime.cpp` into `RenderDeviceSession`, `FrameGraphSession`, and event-driven `FrameOrchestrator` with cross-frame `Prepare(N+1)` || `Encode(N)` overlap) keeps each change focused, cleanly verifiable under `MockRenderBackend`, and regression-free across all GPU test suites.

## Decisions

### 1. 3-Thread-Domain `RenderThreadSystem` (`CoordinatorWakeup` + `RenderFramePool` + `RenderBackgroundPool`)
- **Decision**: Link `Aurora.FrameBackend.Static` into `Aurora.Core.Static` (matching the target dependency matrix `FB_CMN --> AU_CORE`) and introduce `RenderThreadSystem` built on `sky::ThreadPool`.
- **Two Dedicated Worker Pools**:
  - `RenderFramePool`: short-latency per-frame Prepare and Encode workers (`clamp(frameWorkers, 1, 6)`), each attaching a `FrameWorkerContext` with `workerIndex` and decoupled `PrepareArena[2]` (so `Prepare(N+1)` never aliases `FrameSlot` memory used by `Encode(N)`).
  - `RenderBackgroundPool`: long-latency throughput pool (`clamp(backgroundWorkers, 1, 4)`) with `BackgroundWorkerContext` for parallel texture/mesh decoding, `MaterialParamBlob` packing, hot-reload staging, shader compilation, and readback post-processing—strictly isolated from `RenderFramePool` to prevent head-of-line blocking.
- **Event-Driven Wakeup (`CoordinatorWakeup`) & `AsyncCompletionQueue`**:
  - `CoordinatorWakeBit` bitmask (`PACKET_ARRIVED`, `PREPARE_DONE`, `ENCODE_DONE`, `GPU_COMPLETED`, `ASYNC_JOB_DONE`, `CONTROL_CHANGED`, `SHUTDOWN`) accumulated atomically.
  - When idle, `Wait()` sleeps indefinitely on `std::condition_variable::wait()` (0 idle wakeups/sec); when GPU work without OS callback is in flight, `WaitFor(timeout)` provides bounded fallback.
  - `AsyncCompletionQueue` is a bounded mutex-guarded MPSC queue that triggers `CoordinatorWakeup::Wake(ASYNC_JOB_DONE)` whenever a background worker pushes a completion.
- **Shared Pool in `ScenePrepareScheduler`**:
  - Add an optional `ThreadPool *externalPool = nullptr` field to `ScenePrepareInit`; when non-null, `ScenePrepareScheduler` dispatches onto the borrowed `RenderFramePool` instead of creating a duplicate private `ThreadPool`.

### 2. Typed Immutable `ISceneExtensionSnapshot`
- **Decision**: Add `engine/aurora/core/include/aurora/renderer/ISceneExtensionSnapshot.h` to `Aurora.Renderer.Interface` (header-only, zero RTTI / zero `dynamic_cast`).
- **Cross-DLL Safe Type Identity**:
  - `SceneExtensionTypeId` is a 64-bit deterministic FNV-1a hash of a unique qualified string literal (`constexpr SceneExtensionTypeId MakeSceneExtensionTypeId(std::string_view name)`), guaranteeing identical IDs across `Aurora.Render`, `SandboxModule`, `Terrain`, `Vegetation`, `Weather`, and `Particle` DLLs without `typeid` or `dynamic_cast`.
  - Concrete snapshots inherit `SceneExtensionSnapshotBase<Derived, NameLit>` (or implement `GetTypeId() const noexcept override`) and are carried as immutable `std::shared_ptr<const ISceneExtensionSnapshot> snapshot` on `FrameExtensionPayload`.
  - `CastExtensionSnapshot<T>(const ISceneExtensionSnapshot *)` verifies `snapshot->GetTypeId() == T::kTypeId` before `static_cast<const T *>`, returning `nullptr` on mismatch.
  - Legacy `FrameExtensionPayload::bytes` stays intact during Phase 3 so existing extensions keep working until Phase 4 migrates each consumer.

### 3. Multi-Threaded 6-SlotMap `RenderResourceManager`
- **Handle Allocation & Pointer Stability**:
  - Public `RenderResourceHandles.h` defines 6 generational handles (`MeshResHandle`, `TextureResHandle`, `MaterialTemplateResHandle`, `MaterialInstanceResHandle`, `BufferResHandle`, `ImageResHandle`) and a thread-safe Host-side `ResourceHandleAllocator` so Host can allocate handles immediately when building `FramePacket` without waiting on Coordinator.
  - Internal `PagedSlotMap<Tag, Entry>` allocates fixed 1024-slot heap pages (`std::unique_ptr<Page>`), never moving or reallocating existing slots on growth.
  - **Concurrency Invariant (TSAN-clean, Lock-Free Prepare Reads)**:
    1. Host thread allocates handles via `ResourceHandleAllocator` and submits immutable decode/pack/hot-reload requests.
    2. `RenderBackgroundPool` workers decode/validate/pack CPU data and `MaterialParamBlob`s completely off-coordinator, pushing finished packages to `AsyncCompletionQueue` and waking Coordinator with `ASYNC_JOB_DONE`.
    3. Coordinator is the **sole writer** to all 6 `PagedSlotMap`s, LRU lists, budget counters, and `IRenderBackend` calls. `DrainAsyncCompletions()` and `EvictOverBudget()` run strictly at the **frame boundary** when `!prepareInFlight`.
    4. During parallel `Prepare(N)`, `RenderFramePool` workers read frozen slot metadata (`FindTextureReadOnly`, `FindMeshReadOnly`, `FindMaterialTemplateReadOnly`, `FindMaterialInstanceReadOnly`) with zero mutexes because Coordinator mutates no slots while Prepare is in flight and `PagedSlotMap` pages never move.
- **6 Resource Kinds & Fallback Guarantees**:
  - `TextureResource`: `AssetKey`, `BackendImageDesc`, `ResidencyState`, `residentTopMip`/`requestedTopMip`, `ImageHandle gpuImage`, `BindlessHandle`, `refCount`, `pinnedUntilSerial`, `bindingVersion`, intrusive LRU prev/next indices. Four built-in 1x1 RGBA8 fallback textures (`WHITE`, `BLACK`, `FLAT_NORMAL`, `ERROR_CHECKER`) are created at `Init()` so `ResolveTextureImage(handle, fallback)` always returns a valid `ImageHandle`.
  - `MeshResource`: `AssetKey`, `VertexSemanticMask`, `AABB bounds`, `MeshLodDesc[]`, `BufferHandle vertexBuffer`, `BufferHandle indexBuffer`, offsets/sizes, `bindingVersion`, optional CPU geometry retention (default released immediately after upload completion).
  - `MaterialTemplateResource` + `MaterialInstanceResource`: N instances share 1 `MaterialTemplateResource` (variant map `(tag, vertexMask, skinned) -> ShaderHandle` + `MaterialSchema` + render state + optional placeholder shader fallback); each `MaterialInstanceResource` holds `MaterialTemplateResHandle`, pre-packed `MaterialParamBlob` (contiguous bytes + texture/sampler slots packed once on `RenderBackgroundPool`), and `bindingVersion`.
  - `BufferResHandle` & `ImageResHandle`: first-class persistent resources for Features/Pipeline with `CreatePersistentBuffer`/`CreatePersistentImage`, `Pin*`, and deterministic serial retirement.
- **Targeted Atomic Hot-Reload & Serial Retirement**:
  - Hot-reload jobs carry `(handle, expectedRevision + 1)` to `RenderBackgroundPool`. Upon completion at the frame boundary, Coordinator allocates a fresh backend `ImageHandle`/`BufferHandle`, submits upload, swaps the slot's active GPU handle atomically **without changing the logical `TextureResHandle`/`MeshResHandle`**, increments `bindingVersion`, and pushes the old GPU handle into `SerialRetirementQueue` with `retireAfterSerial = lastSubmittedSerial`.
  - Failed hot-reload or corrupt CPU payload transitions only to `FAILED` (or retains the prior valid GPU handle when one exists) without invalidating sibling resources.
- **Three-Tier Memory Budgets & O(1) Intrusive LRU**:
  - Tier 1 (`maxCpuDecodeBytes`): caps in-flight decoded CPU staging memory; released immediately once uploaded.
  - Tier 2 (`maxUploadBytesPerFrame`, `maxInflightUploadBytes`): throttles `StreamingUploadBatch` admissions per frame; deferred items stay queued in `UPLOADING` / `PARTIAL_RESIDENT` and drain smoothly on subsequent ticks.
  - Tier 3 (`maxGpuTextureBytes`, `maxGpuGeometryBytes`): unreferenced (`refCount == 0`) resident textures/meshes join an O(1) intrusive doubly-linked LRU; over-budget eviction selects oldest entries satisfying `completedSerial >= pinnedUntilSerial`, moves them through `EVICTING -> UNLOADED`, unregisters bindless slots, and retires GPU handles through `SerialRetirementQueue`.

### 4. O(N) Scene Freeze & Zero-Copy Chunked `PreparedScene`
- **O(N) `CpuSceneStore::Freeze()`**: Replace `std::find(skinning->begin(), ...)` and `std::find(instances->begin(), ...)` with `std::unordered_set<const void *>` deduplication while preserving deterministic insertion order.
- **Zero-Copy Chunked `PreparedScene`**:
  - Instead of serializing every `PreparedDrawPacket` and `PreparedPointLight` into `PrepareProducts` byte streams via `std::memcpy` and re-decoding them in `CollectPreparedScene`, allocate per-view, per-chunk typed output buckets (`std::vector<ChunkDrawBucket>` / `std::vector<ChunkLightBucket>`) sized to the exact partition chunk count in `BuildPreparedSceneProgram`.
  - Each `ExtractViewMeshes` / `ExtractViewLights` chunk writes exclusively to `buckets[context.Chunk().index]` (zero contention, zero mutex, zero `memcpy` serialization).
  - `CollectPreparedScene` merges buckets strictly in ascending `chunkIndex` (`0 .. chunkCount - 1`) and applies the existing deterministic `DrawLess` / `EntityOrder` sort, guaranteeing identical bit-for-bit output with zero byte-stream overhead.

## Risks / Trade-offs

- **Two-step Phase 3 migration**: Keeping legacy `ResourceCatalog` / `ResourceUploader` active in Phase 3A avoids breaking 15+ existing GPU tests before Phase 3B splits `RendererRuntime.cpp` and wires `FrameOrchestrator`. Phase 3A thoroughly exercises the new `RenderResourceManager` and `RenderThreadSystem` via `MockRenderBackend` multi-threaded stress tests.
- **No `throw`/`try`/`catch`/`dynamic_cast`**: All new code follows `AGENTS.md` strictly—explicit `std::variant<FrameError, T>` / `std::optional<RendererError>` returns and `SceneExtensionTypeId` checked casts.
