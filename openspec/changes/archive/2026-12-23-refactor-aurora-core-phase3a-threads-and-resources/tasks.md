## 1. OpenSpec & Architecture Alignment
- [x] 1.1 Audit `engine/aurora/core`, `ThreadPool`, `ScenePrepareScheduler`, `CpuSceneStore`, `PreparedScene`, and `MockRenderBackend`
- [x] 1.2 Validate `refactor-aurora-core-phase3a-threads-and-resources` OpenSpec artifacts via `openspec validate`

## 2. Public Typed Contracts (`Aurora.Renderer.Interface`)
- [x] 2.1 Add `ISceneExtensionSnapshot.h` (cross-DLL 64-bit `SceneExtensionTypeId`, `SceneExtensionSnapshotBase`, `CastExtensionSnapshot`/`FindExtensionSnapshot`) and wire `snapshot` onto `FrameExtensionPayload`
- [x] 2.2 Add `RenderResourceHandles.h` (6 generational handles, thread-safe Host `ResourceHandleAllocator`, `ResidencyState`, `FallbackTextureKind`, `MaterialParamBlob`, 3-tier budget and stats structs)

## 3. 3-Thread-Domain `RenderThreadSystem` & Shared Frame Pool
- [x] 3.1 Link `Aurora.FrameBackend.Static` into `Aurora.Core.Static` in `engine/aurora/core/CMakeLists.txt`
- [x] 3.2 Implement `RenderThreadSystem.{h,cpp}` (`CoordinatorWakeBit`, `CoordinatorWakeup`, `FrameWorkerContext` with `PrepareArena[2]`, `BackgroundWorkerContext`, `RenderFramePool`, `RenderBackgroundPool`, MPSC `AsyncCompletionQueue`)
- [x] 3.3 Support borrowed `externalPool` (`ThreadPool*`) in `ScenePrepareScheduler`

## 4. Multi-Threaded 6-SlotMap `RenderResourceManager`
- [x] 4.1 Implement `PagedSlotMap.h` (fixed 1024-slot pages with stable pointer addresses across multi-page growth)
- [x] 4.2 Implement `RenderResourceManager.{h,cpp}` over `IRenderBackend` + `RenderThreadSystem` + `SerialRetirementQueue` (6 SlotMaps, built-in 1x1 fallback textures, `MaterialTemplate`/`MaterialInstance` split, parallel `RenderBackgroundPool` decode & `MaterialParamBlob` packing, frame-boundary merge, targeted atomic hot-reload, 3-tier budgets, O(1) intrusive LRU eviction, persistent `BufferResHandle`/`ImageResHandle`, and `OnDeviceLost`/`Shutdown` zero-leak cleanup)

## 5. O(N) Scene Freeze & Zero-Copy Chunked `PreparedScene`
- [x] 5.1 Replace O(N^2) `std::find` dedup in `CpuSceneStore::Freeze()` with O(N) hash-set dedup preserving insertion order
- [x] 5.2 Refactor `PreparedScene.{h,cpp}` to write typed per-chunk buckets merged strictly by ascending `chunkIndex` without byte-stream `memcpy` round-trips

## 6. Headless Multi-Threaded Stress Tests & Verification
- [x] 6.1 Add contract tests in `RendererContractTest.cpp` for `ISceneExtensionSnapshot` and `RenderResourceHandles`
- [x] 6.2 Add `RenderThreadSystemTest.cpp` and `RenderResourceManagerTest.cpp` in `Aurora.Renderer.ResourceTest` covering multi-threaded decode/pack/hot-reload/fallback/budget/LRU/serial-retirement/device-lost under `MockRenderBackend`
- [x] 6.3 Add `CpuSceneStore::Freeze()` O(N) & `PreparedScene` multi-worker chunk-determinism checks in `PreparedSceneTest.cpp`
- [x] 6.4 Run `openspec validate`, `test_cmake_source_ownership.py`, ASCII/coding-rule checks, full CPU test suites, and GPU regression tests
- [x] 6.5 Present verification summary, archive readiness, and proposed commit message + file list to the user for explicit confirmation before archiving or committing
