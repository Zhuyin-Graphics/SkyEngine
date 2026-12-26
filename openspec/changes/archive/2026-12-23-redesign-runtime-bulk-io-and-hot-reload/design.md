# Design: Redesign Runtime Bulk I/O, Non-Blocking Closures, and Precision Hot-Reload (Stage 4)

## Context

Stages 1–3 established clean VFS identity, `SPRD v3` Header/Bulk separation, `SCAT v1` `catalog.bin`, unified `configs/cook_targets.jsonc`, content-addressed `AssetDdc`, and single-target `Intermediate/cooked/<target>/` materialization. However, runtime loading and hot-reload still carry V2 architectural bottlenecks:
- Every loaded `AssetBase` with bulk holds an open `FilePtr bulkFile` directly, pinning OS FDs on loose bundles, racing with Windows `ReplaceFileAtomic` (especially on non-NTFS volumes or DDC hits), and forcing `PinBulkForReload()` to copy entire multi-hundred-MiB bulk sections into RAM on reload.
- `NativeFile::EnsureReadHandle()` locks `handleMutex` and calls `fstat`/`GetFileSizeEx` on every `ReadRange`, creating contention across `.pkg` entries sharing one volume `NativeFile`.
- `LoadAsset` and `CompleteCookMember` can poison `AssetManager::assets` and `reverseDeps` if `PublishProducts` or `NotifyProductsPublished` commits v2 while v1 is being read.
- `LoadAssetClosureAsync` executes `LoadAssetClosure` synchronously on an `ioPool` thread and calls `BlockUntilLoaded()`, starving the 2–4 thread `ioPool`.
- `AssetDataBase::Gather` holds `assetMutex` while acquiring `builderMutex`, inverting `AssetBuilderManager::PrepareRequest` (`builderMutex` → `assetMutex`).
- `AsyncAssetSlot<T>` never checks for republished UUIDs; `SoftBodyComponent` and `ParticleSystem` react to global `GetProductChangeSerial()` by re-triggering all instances; and `SceneAssetSource::Refresh` wipes all `materialCache`, `cache`, `skeletalCache`, `meshPayloads`, and `assets` whenever a single texture changes.

## Goals / Non-Goals

**Goals:**
- Zero OS FD ownership on `AssetBase`; zero `PinBulkForReload` RAM copies; bounded open FD count (default 32) on loose bundles and lock-free shared-FD `pread64`/OVERLAPPED reads on `.pkg` volumes.
- Zero Windows `ERROR_ACCESS_DENIED` / `ERROR_SHARING_VIOLATION` when replacing or deleting cooked products during live reads (including `CookEngine` DDC materialization and `DeleteAsset`).
- Zero cache poisoning on concurrent load vs publish/reload, with single deterministic reload notification per publication.
- Strictly non-blocking `LoadAssetClosureAsync` state machine with `AssetExecutor` worker thread-role assertions in `BlockUntilLoaded()`.
- Zero AB-BA lock inversions across `AssetDataBase`, `AssetBuilderManager`, and `AssetManager`.
- O(1) per-UUID generation hot-reload across `AsyncAssetSlot<T>` and domain consumers; precision reverse-dependency invalidation, cancellable `ReadBulkAsync`, and post-upload CPU staging release in `SceneAssetSource`.

**Non-Goals:**
- Changing the on-disk `SPRD v3` or `SCAT v1` binary format (stable from Stage 2).
- Rewriting `package_project.py` into C++ `AssetTool pack` (Stage 5).
- Adding GPU-direct decompression (DirectStorage/MetalIO); `BulkIoService` establishes the clean handle-free `BulkSliceRef` + priority async queue seam that platform GPU-direct backends can plug into later.

## Decisions

### 1. Handle-Free `BulkIoService` & Immutable Dev Generation Links

`BulkIoService` (`engine/framework/{include,src}/framework/asset/BulkIoService.{h,cpp}`) inherits `sky::Singleton<BulkIoService>` so all modules share one process-wide service.

- **Pure-value `BulkSliceRef`** on `AssetBase`:
  `{ uint64_t backingId; uint64_t offset; uint64_t size; uint64_t checksum; uint32_t generation; }`.
- **Two backing modes**:
  1. **Container / Read-Only mode** (`.pkg` `PackageFile`, read-only `BundleFS`, or non-native/virtual `IFile`): `RegisterContainerBacking(FilePtr file, uint64_t offset, uint64_t size, uint64_t checksum, uint32_t generation)` keeps the shared container `FilePtr` (1–4 volume handles total for `.pkg`; zero per-asset OS FDs). On `NativeFile`, an atomic `handleReady` flag + immutable cached size (`IsReadOnly()` or `CacheImmutableSize`) allows concurrent `ReadRange` calls on a shared `.pkg` volume to bypass `handleMutex` and `fstat`/`GetFileSizeEx`.
  2. **Loose Writable Dev/Editor mode** (`NativeFileSystem` with `!IsReadOnly()`): `RegisterLooseBacking(const NativeFileSystemPtr &bundleFs, const FilePath &relPath, const Uuid &uuid, uint64_t offset, uint64_t size, uint64_t checksum, uint32_t generation)` materializes an immutable generation link at `<bundleRoot>/.bulk_gen/<uuid>.g<gen>.bin` via O(1) `std::filesystem::create_hard_link` (falling back to atomic file copy only if hard-linking is unsupported on the filesystem).
     - Reads go through `BulkIoService`'s **bounded LRU FD pool** (default `maxOpenHandles = 32`, storing `std::unordered_map<uint64_t, LruEntry>` + `std::list` LRU order). `NativeFile` handles are opened lazily on first `ReadRange` and evicted when the pool exceeds `maxOpenHandles`.
     - Because `<bundleRoot>/<xx>/<uuid>.bin` is NEVER kept open or referenced for bulk reads after header load, `PublishProducts`, `CookEngine` DDC materialization, and `DeleteAsset` can replace or delete `<xx>/<uuid>.bin` on Windows and POSIX with zero `ERROR_ACCESS_DENIED` and zero `PinBulkForReload()`.
     - `AssetBase` retains a `std::shared_ptr<const BulkBackingToken>`. When the last `AssetBase` (and any in-flight `ReadAsync` task) drops the token—either via `ReleaseBulk()`, cache eviction, or destruction—the token destructor calls `BulkIoService::ReleaseBacking(backingId)`, which evicts any cached LRU FD and unlinks `.bulk_gen/<uuid>.g<gen>.bin` cleanly.
     - `BulkIoService::SweepStaleGenerations(bundleRoot)` removes any leftover `.bulk_gen/` files from prior crashes on bundle mount / reset. `CookEngine` orphan scans and `python/package_project.py` explicitly skip `.bulk_gen`.
- **Cancellable Priority Async Reads**:
  - `BulkReadToken` (`std::atomic<bool> cancelled{false}`, `Cancel()`, `IsCancelled()`).
  - `BulkIoService::Read(backingId, sliceOffset, size, outBytes)` (sync) and `BulkIoService::ReadAsync(BulkReadRequest, onComplete)` (runs on `AssetExecutor::ioPool`, short-circuits before and after I/O when cancelled, invoking callback with `AssetLoadError::Cancelled` and empty bytes).
  - `AssetBase::ReadBulk(offset, size)` and `AssetBase::ReadBulkAsync(offset, size, onReady, token)` delegate cleanly to `BulkIoService` (or build-side `immutableBulk`/`bulk` when present).

### 2. Per-UUID Monotonic Generations & Anti-Poisoning `LoadAsset` / `CompleteCookMember`

- `AssetManager` maintains:
  - `std::atomic<uint64_t> nextAssetGeneration{1}`
  - `uint64_t resetEpoch = 1` (guarded by `slotMutex`)
  - `std::unordered_map<Uuid, uint64_t> assetGenerations` (guarded by `slotMutex`)
- `AssetManager::GetAssetGeneration(const Uuid &uuid) const`:
  - Returns `assetGenerations[uuid]` if present, otherwise `resetEpoch`.
  - Whenever `NotifyProductsChanged` publishes/invalidates `affected` UUIDs (the changed set plus BFS over `reverseDeps`), each `id` in `affected` is stamped with `assetGenerations[id] = nextAssetGeneration.fetch_add(1, std::memory_order_acq_rel) + 1` under `slotMutex`.
  - On `ResetRuntimeState()`, `assetGenerations.clear()` and `resetEpoch = nextAssetGeneration.fetch_add(1, std::memory_order_acq_rel) + 1`, guaranteeing strict monotonicity across sessions.
- **Anti-poisoning retry in `LoadAsset` and `CompleteCookMember`**:
  - Snapshot `const uint64_t observedGen = GetAssetGeneration(uuid)` *before* `OpenFile(uuid)`.
  - Perform `OpenFile`, `ReadPrefixAndHeader`, and `BulkIoService` binding outside `slotMutex`.
  - Under `slotMutex`, verify `GetAssetGeneration(uuid) == observedGen`. If mismatched (concurrent publish raced our read), discard the stale `AssetBase` without mutating `assets` or `registeredForwardDeps`/`reverseDeps` and retry (bounded, max 4 attempts; return `AssetLoadError::Cancelled` / retry failure if continuously mutated).
- **Single Reload Notification**:
  - `OnCookFinished` records the generation at dispatch (`dispatchGeneration`); if `PublishProducts` already advanced `GetAssetGeneration(uuid)` during the cook, `OnCookFinished` skips the duplicate `NotifyProductsChanged` broadcast and redundant catalog reload.
  - `NotifyProductsPublished` delegates catalog invalidation cleanly to `NotifyProductsChanged` once instead of reloading `catalog.bin` twice.

### 3. Non-Blocking `LoadAssetClosureAsync` State Machine & Thread-Role Assertions

- `AssetExecutor` registers a `ThreadContextFactory` on `ioPool`, `loaderPool`, and `cookPool` setting a `thread_local AssetThreadRole` (`Io`, `Loader`, `Cook`; default `External`). `ThreadPool::Stop()` leaves worker TLS clean without clobbering the destroyer's TLS.
- `AssetBase::BlockUntilLoaded()` asserts `!AssetExecutor::IsIoThread() && !AssetExecutor::IsLoaderThread()` so any future blocking call inside `ioPool`/`loaderPool` fails loudly in Debug/Develop builds.
- `AssetBase::AddCompletionCallback(std::function<void()> cb)`: under `asyncMutex`, if `status` is already `LOADED` or `FAILED`, runs `cb()` immediately outside `asyncMutex`; otherwise appends to `completionCallbacks` and `CompleteAssetLoad` swaps & invokes all callbacks outside `asyncMutex` immediately after signaling `AssetLoadBarrier`.
- `AssetManager::LoadAssetAsync` gains an optional completion callback overload `LoadAssetAsync(uuid, policy, onResolved)` that runs header I/O on `ioPool` and invokes `onResolved(asset, error)` without blocking.
- `AssetClosure::LoadAssetClosureAsync` drives a lock-protected `ClosureState`:
  - `DispatchNode(uuid)` increments `pendingNodes`, calls `LoadAssetAsync(uuid, policy, ...)`, and upon asset resolution registers `asset->AddCompletionCallback(...)`.
  - When `asset` reaches terminal (`LOADED`/`FAILED`), the callback records `edges[uuid] = deps`, dispatches all newly discovered `dep`s (incrementing `pendingNodes` before decrementing for `uuid`), and decrements `pendingNodes`.
  - When `pendingNodes` reaches `0`, a deterministic DFS over `edges` from `rootUuid` computes `hasCycle` and `AssetLoadError::DependencyCycle` failures, publishes `request->result`, sets `resolved = true`, and fulfills `request->promise` (zero `BlockUntilLoaded()` calls anywhere).
  - `AssetClosureRequest::Cancel()` sets `cancelled = true` so newly scheduled nodes settle immediately with `AssetLoadError::Cancelled`.

### 4. Lock-Order Discipline & AB-BA Fix

Canonical global lock acquisition order (outermost → innermost):
`InFlightLoad::mutex` → `AssetBuilderManager::configMutex` → `AssetDataBase::mutationMutex` → `AssetBuilderManager::builderMutex` → `AssetDataBase::assetMutex` → `AssetManager::bundleMutex` / `AssetManager::slotMutex` → `BulkIoService::mutex` → `AssetBase::bulkMutex` → `AssetBase::asyncMutex`.

- `AssetDataBase::Gather()` snapshots `GetSources()` under `assetMutex`, releases `assetMutex`, then calls `QueryType()` (`builderMutex`) outside `assetMutex`, eliminating the confirmed 3-thread deadlock with `PrepareRequest` (`builderMutex` → `assetMutex`) + `RegisterBuilder`/`UnRegisterBuilder`.
- `AssetManager::MountOrReplaceProductBundle` releases `bundleMutex` before calling `productCatalogs.Invalidate(...)`.

### 5. Per-UUID Hot-Reload Consumers & `SceneAssetSource` Precision Invalidation + Async Bulk

- **`AsyncAssetSlot<T>`**: stores `boundGeneration = 0` and `autoReload = true`. On `Advance()`/`Poll()`/`ConsumeIfReady()`, compares `manager->GetAssetGeneration(requestedId) != boundGeneration`: if changed, resets cached `asset`/`applied`/`failed` and issues a fresh non-blocking `Request(requestedId)`, allowing Audio, Terrain, and Vegetation components to hot-reload automatically when their specific UUID (or upstream dependency) changes while ignoring unrelated edits.
- **Domain Consumers**:
  - `SoftBodyComponent`, `ParticleSystem`, `WeatherVolumeComponent`, `AnimationWorldSystem`, and `PhysicsBodyComponent` track per-UUID `GetAssetGeneration(id)` instead of tearing down or re-polling all instances on global `GetProductChangeSerial()`.
  - Single-shot bulk decoders (`AudioClipResource` for non-streaming load modes, `AnimationAsset` inside `GetOrCreateResource`) call `asset.ReleaseBulk()` immediately after extracting runtime data, freeing the `.bulk_gen` link immediately while streaming consumers (`TerrainSystem`, `PVSLoader`, `NavigationSystem` streaming, `AudioLoadMode::Streaming`) retain handle-free `BulkSliceRef`s.
- **`SceneAssetSource` & `RenderSceneBridge`**:
  - Maintain exact reverse dependency maps recorded on cache insertion:
    - `textureToMaterials[texId]` → `std::unordered_set<Uuid>` (material / materialInstance IDs)
    - `materialToMeshes[matId]` → `std::unordered_set<Uuid>` (mesh IDs)
    - `assetToSkeletalKeys[id]` → `std::unordered_set<SkeletalCacheKey>` (covering `meshId`, `matId`, `skinId`, `rigId`)
  - In `SceneAssetSource::Refresh()`:
    - Expand `dirty` strictly along `textureToMaterials`, `materialToMeshes`, and `assetToSkeletalKeys` (removing the coarse `anyImageOrMaterial` flag!).
    - Only invalidate `meshPayloads` when the **mesh UUID itself** is dirty—a texture or material edit invalidates only the referencing materials and `cache`/`skeletalCache` bindings while preserving `meshPayloads` geometry buffers and all unrelated textures/materials/meshes/rigs!
    - Stop unconditionally clearing `skeletalCache` on global `rigSerial`; check each cached `rigId`'s generation/revision against `AssetManager::GetAssetGeneration(rigId)` (and only clear all rigs when `rigSource` pointer itself changes).
  - **Async Bulk in `SceneMaterialCompilation::Asynchronous`**:
    - `ResolveGeometry` and `ResolveImage` dispatch cancellable `ReadBulkAsync` tasks (`BulkReadToken`) on `ioPool` when `compilation == SceneMaterialCompilation::Asynchronous`, returning pending `{}` until ready, cancelling stale pending bulk jobs on reload/eviction/destruction.
  - **Post-Upload Staging Release**:
    - `ISceneResourceSource` adds `virtual void OnResourceResident(const RenderResourceKey &) {}` called from `RenderSceneBridge::OnEvent` upon `ResourceStateChanged` with `RenderResourceState::RESIDENT`.
    - `SceneAssetSource::OnResourceResident(key)` marks the matching uploaded image/mesh payload as GPU-resident and reclaims temporary CPU staging bytes when no longer needed (or drops redundant CPU copy for single-use texture payloads while preserving metadata/bounds for steady-state frames).

## Risks / Trade-offs

- **Hard-link fallback on non-hard-link filesystems (e.g., FAT32/exFAT)**: `BulkIoService::RegisterLooseBacking` detects `create_hard_link` error and transparently falls back to copying the file into `.bulk_gen/<uuid>.g<gen>.bin`.
- **Stale `.bulk_gen/` files after hard process crash**: `BulkIoService::SweepStaleGenerations` cleans `.bulk_gen/` whenever a writable bundle is mounted in `AssetManager` or reset in `ResetRuntimeState()`, and `CookEngine` / `package_project.py` ignore `.bulk_gen/`.
- **`SceneAssetSource::OnResourceResident` vs multi-entity reuse**: If a second actor later attaches the same already-resident mesh/texture, `RenderSceneBridge` checks `published` / `ResourceCatalog` residency or re-resolves from `SceneAssetSource` if needed; therefore `OnResourceResident` drops the raw bulk backing token on render-only `Asset<Texture>` (keeping `Asset<Mesh>` bulk readable if Physics needs it) and only trims `SceneAssetSource` temporary staging buffers without breaking `RenderSceneBridge`'s `ResourceCpuReady` contract for newly bound entities.
