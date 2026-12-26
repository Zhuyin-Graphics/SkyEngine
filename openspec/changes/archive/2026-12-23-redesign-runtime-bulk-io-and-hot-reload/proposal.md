# Proposal: Redesign Runtime Bulk I/O, Non-Blocking Closures, and Precision Hot-Reload (Stage 4)

## Why

Runtime asset loading still suffers from five structural flaws identified in the V3 audit: (1) every loaded asset with bulk binds an open `FilePtr` OS handle directly on `AssetBase`, causing FD exhaustion on loose bundles, Windows `ERROR_ACCESS_DENIED` races during cook/DDC replacement, and unbounded RAM spikes in `PinBulkForReload()`; (2) `LoadAsset` and `CompleteCookMember` can poison `AssetManager::assets` and `reverseDeps` when a newer version publishes mid-read; (3) `LoadAssetClosureAsync` blocks `ioPool` workers by synchronously calling `BlockUntilLoaded()`, risking pool starvation/deadlock; (4) `AssetDataBase::Gather` and `AssetBuilderManager::PrepareRequest` invert `assetMutex`/`builderMutex`; and (5) `AsyncAssetSlot<T>` lacks hot-reload awareness while `SceneAssetSource` wipes almost the entire scene cache on a single texture edit and never uses `ReadBulkAsync` or post-upload CPU payload release.

## What Changes

- **Handle-free `BulkIoService` & immutable dev generation backing** (`Core` + `Framework`):
  - Add an atomic lock-free handle fast path on `NativeFile` so concurrent `.pkg` volume range reads avoid `handleMutex` contention.
  - Introduce cross-DLL `Singleton<BulkIoService>` managing read-only container handles (`.pkg` shared volume FDs) and a bounded LRU FD pool (default 32 handles) over immutable dev/editor generation links (`.bulk_gen/<uuid>.g<gen>.bin`) with priority/cancellable `ReadAsync`.
  - Replace `AssetBase::bulkFile`, `ownedBulk`, `BindProductBulk`, and `PinBulkForReload` (**BREAKING**: remove `PinBulkForReload` and `PinActiveBulkBeforeReplace`) with pure-value `BulkSliceRef` + lightweight RAII `BulkBackingToken` that reclaims retired generation links on `ReleaseBulk()` or destruction.
  - Ignore `.bulk_gen/` in `CookEngine` orphan scans and `python/package_project.py` staging.
- **Anti-poisoning per-UUID generations, non-blocking closures, and lock-order hardening** (`Framework`):
  - Add monotonic per-UUID `AssetManager::GetAssetGeneration(uuid)` (monotonically advancing across publishes, transitive invalidations, and `ResetRuntimeState()`) and generation-guarded retry loops in `LoadAsset` and `CompleteCookMember`; eliminate duplicate reload notifications and redundant catalog invalidations.
  - Add worker thread-role TLS tracking (`Io`, `Loader`, `Cook`, `External`) on `AssetExecutor` and enforce `SKY_ASSERT` in `AssetBase::BlockUntilLoaded()` against `ioPool`/`loaderPool` threads.
  - Rewrite `LoadAssetClosureAsync` as a non-blocking callback state machine (zero `BlockUntilLoaded()` calls on worker threads, optional `Cancel()`, deterministic diamond dedup & cycle detection) backed by `AssetBase::AddCompletionCallback` and callback-enabled `LoadAssetAsync`.
  - Eliminate the `AssetDataBase::Gather` ↔ `AssetBuilderManager::PrepareRequest` AB-BA lock inversion by snapshotting sources before querying `AssetBuilderManager`.
- **Per-UUID hot-reload consumers, `SceneAssetSource` precision invalidation & async bulk** (`Framework` + `Aurora` + domains):
  - Upgrade `AsyncAssetSlot<T>` with O(1) per-UUID generation hot-reload (benefiting Audio, Terrain, Vegetation) and migrate `SoftBodyComponent`, `ParticleSystem`, `WeatherVolumeComponent`, `AnimationWorldSystem`, and `PhysicsBodyComponent` off coarse global serial clears onto per-UUID generation checks.
  - Replace `SceneAssetSource`'s coarse `anyImageOrMaterial` whole-scene wipe and global `rigSerial` clear with exact tracked reverse dependencies (`texture -> material -> mesh/skeletal`, preserving untouched `meshPayloads`, materials, and rigs), wire `ReadBulkAsync` (cancellable) in `SceneMaterialCompilation::Asynchronous` mode, release bulk after single-shot decode (`AudioClipResource` non-streaming, `AnimationAsset`), and hook `RenderSceneBridge::OnEvent(ResourceStateChanged::RESIDENT)` to reclaim uploaded CPU staging bytes in `SceneAssetSource`.

## Capabilities

### New Capabilities

_(None — all requirements refine existing `assets` and `aurora-renderer` capabilities.)_

### Modified Capabilities

- `assets`: Handle-free `BulkIoService` with bounded LRU FD pool and immutable dev generation links (removing `PinBulkForReload`), generation-guarded anti-poisoning `LoadAsset`/`CompleteCookMember`, non-blocking state-machine `LoadAssetClosureAsync` with `AssetExecutor` thread-role assertions, AB-BA lock-order fix in `AssetDataBase::Gather`, and per-UUID generation-aware `AsyncAssetSlot<T>` hot-reload.
- `aurora-renderer`: Precision reverse-dependency invalidation in `SceneAssetSource::Refresh` (zero whole-scene wipe on single texture/material edits, preserving unchanged `meshPayloads` and rigs), cancellable `ReadBulkAsync` support in asynchronous mode, and post-upload CPU staging release via `ResourceStateChanged::RESIDENT`.

## Impact

- **Core**: `engine/core/{include,src}/core/file/FileSystem.{h,cpp}`, `engine/core/platform/{unix,windows}/file/NativeFilePlatform.cpp`
- **Framework**: `BulkIoService.{h,cpp}` (new), `Asset.{h,cpp}`, `AssetManager.{h,cpp}`, `AssetProduct.cpp`, `AssetClosure.{h,cpp}`, `AssetExecutor.{h,cpp}`, `AssetDataBase.cpp`, `CookEngine.cpp`, `AsyncAssetSlot.h`
- **Aurora & Consumers**: `SceneAssetSource.{h,cpp}`, `RenderSceneBridge.{h,cpp}`, `AudioClipResource.cpp`, `AnimationAsset.cpp`, `AnimationWorldSystem.cpp`, `AnimationSkeletonSource.cpp`, `AnimationClipSource.cpp`, `ParticleSystem.cpp`, `SoftBodyComponent.cpp`, `WeatherVolumeComponent.cpp`, `PhysicsBodyResources.cpp`, `PhysicsBodyComponent.cpp`, `python/package_project.py`
- **Tests**: `FrameworkTest`, `Aurora.AdaptorTest`, `Audio.WorldTest`, `Animation.WorldTest`, `Particle.ModuleTest`, `Weather.WorldTest`, `SoftBody.AssetsTest` / `SoftBody.ComponentTest`, `TerrainPluginTest`, `VegetationPluginTest`, `JoltPhysicsTest`, `test_native_package_artifacts.py`.
