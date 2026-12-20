## Context

SkyEngine separates authoring sources (`AssetDataBase`) from cooked binary products (`SPRD v2` bundles loaded by `AssetManager`). Every `AssetHandler::Load()` in the engine deserializes only its own product header payload and stores child references as `Uuid` values; zero handlers dereference `AssetBase::depAssets` during deserialization.

Previously, `AssetManager::LoadAsset` and `AssetManager::DeserializeProduct` treated `SPRD v2` `header.dependencies` as mandatory runtime recursive preloads with cascading parent failure. This caused:
1. A fast-fail vs slow-fail `depAssets` lifetime race (`a14ceee8`) where `FindAsset(dep)` depended on thread scheduling.
2. `World` products (`WorldBuilder` writing all `WorldAssetData::roots` into `header.dependencies` for `ProductAudit`) eagerly loading and immediately discarding every asset across all unloaded streaming cells at world open.
3. Upstream cascading failure blocking legitimate feature policies (`StaticMeshComponent` `overrideMaterial`, inactive material textures per `aurora-resources/spec.md`, per-level `LodGroup` fallback).
4. Duplicated decode/completion logic across `LoadAsset` and `DeserializeProduct`, unpruned `reverseDeps` edges, and downstream consumers with missing `IsLoaded()` checks or inconsistent `AllowCook`/`ProductsOnly` policies.

## Goals / Non-Goals

**Goals:**
- Separate **packaging/audit/invalidation reference metadata** (`SPRD v2` `header.dependencies`) from **runtime single-asset loading** (`AssetManager::LoadAsset` / `LoadAssetAsync`).
- Provide one unified, race-free single-asset load and cook-completion state machine with structured `AssetLoadError`, standalone synchronous barrier completion (`AssetLoadBarrier`), and strict terminal publication order.
- Provide an explicit, caller-owned transitive closure loader (`LoadAssetClosure` / `LoadAssetClosureAsync`) with strict policy propagation, diamond deduplication, deterministic cycle detection, and per-node error diagnostics.
- Keep `reverseDeps` accurate by maintaining paired forward edges and pruning stale edges on reload, publish, and removal.
- Align all 7 audited downstream consumers (`WorldAssetLoader`, `AsyncAssetSlot`, `LodGroupComponent`, `AuroraAssetViews`/`MaterialAsset`/`JoltPhysicsRenderModule`, `ParticleRenderSource`, `RecastModule`, `SandboxSceneDocument`) to explicit feature-layer contracts.
- Cover timing, lifetime, cancellation, retry, coalescing, topology, hot-reload, and feature-boundary edge cases with deterministic barrier-synchronized unit and integration tests.

**Non-Goals:**
- Changing the `SPRD v2` binary wire format or breaking `AssetTool --audit-products` / `package_project.py` closure auditing.
- Altering `AdmitTransientProducts` batch validation semantics.
- Introducing silent fallback textures/shaders in Aurora (feature-layer error reporting remains explicit).

## Decisions

### 1. Decouple `LoadAsset` from implicit transitive recursion (Single-Asset Load + Optional `LoadAssetClosure`)
- **Choice**: `AssetManager::LoadAsset` and `LoadAssetAsync` decode only the requested UUID itself and record `SPRD v2` `header.dependencies` solely as static metadata (`AssetBase::GetDependencies()`, `BuildDependencyGraph()`, `reverseDeps`). Callers requiring transitive loading use explicit `LoadAssetClosure` / `LoadAssetClosureAsync`.
- **Alternatives considered**:
  - *Retain failed `depAsset` in `depAssets` on fast-fail*: Patches one symptom while leaving `World` streaming preloads, `overrideMaterial`/inactive-texture breakage, and dual-layer loading intact.
  - *Orthogonal `ownStatus` + `depStatus` inside `AssetManager` (Bevy hybrid)*: Still forces `AssetManager` to recursively spawn child loads and maintain cross-asset `inFlightDepEdges` state even though every major SkyEngine feature (`SceneAssetSource`, `AnimationWorldSystem`, `PhysicsBodyResources`, `SoftBodyComponent`, `WorldStreaming`) already requests and pins its own typed child assets.
- **Rationale**: Mirrors Unreal Engine's separation of `AssetRegistry` closure metadata from on-demand runtime loading, eliminates hidden lifetime coupling through `depAssets`, and places failure policies in the feature layer where domain semantics belong.

### 2. Standalone `AssetLoadBarrier` decoupled from `ThreadPool::TaskNode`
- **Choice**: Replace the empty-callable `TaskNode` barrier with a standalone idempotent `AssetLoadBarrier` (`std::promise<void>` + `std::shared_future<void>` + `std::atomic_flag`) in `AssetExecutor`, leaving `engine/core/async/ThreadPool` untouched, and invoke it inside a single `AssetManager::FinalizeLoad()` helper used by both `LoadAsset` and `CompleteCookMember`.
- **Order**: (1) remove/clear pending cook/slot state if applicable → (2) store `loadError` and `status` with release semantics → (3) `CompleteLoadBarrier(barrierNode)` synchronously satisfies `GetWaitHandle()` and wakes dependent tasks → (4) `PostToMain` broadcasts `OnAssetLoaded` and `OnAssetLoadFinished(status, error)`.
- **Rationale**: Eliminates the redundant thread-pool bounce and guarantees that any waiter woken by `BlockUntilLoaded()` or notified by `OnAssetLoadFinished` observes a consistent terminal status, structured error, and ready wait handle without race windows.

### 3. Register on-demand cook placeholders before releasing the per-UUID load slot lock
- **Choice**: When `OpenFile(uuid)` misses under `AssetLoadPolicy::AllowCook`, register the `LOADING` placeholder and `pendingJobs`/`pendingOwners` entry under `slotMutex` while still holding `slotLock`, then unlock `slotLock` and release the slot before invoking `cookRunner->Request` or `AssetBuilderManager::BuildRequest`.
- **Rationale**: Closes the race window between `LoadAsset` and concurrent `SaveAsset`/`LoadAsset` calls while still keeping the per-UUID slot lock released across synchronous cook callbacks.

### 4. Paired forward-edge tracking for `reverseDeps` pruning
- **Choice**: Maintain `registeredForwardDeps[uuid]` alongside `reverseDeps` under `slotMutex`, updating edges atomically on product load, publish (`PublishProducts`), and removal (`RemoveProductsFromWritableBundles`).
- **Rationale**: Prevents unbounded growth and stale invalidation broadcasts when an asset's dependency set changes across edits or deletions.

### 5. Downstream feature alignment
- **`AsyncAssetSlot`**: Switch to `LoadAssetAsync(..., policy)` with default `AssetLoadPolicy::ProductsOnly`, explicit `GetType()` check, and stored `AssetLoadError` / diagnostic string instead of silent `asset.reset()` on failure.
- **`LodGroupComponent`**: Refresh via `ProductsOnly` on `SetLodGroupUuid`, `OnDataChanged`, `OnAttachToWorld`, and `OnSerialized`, exposing `HasLodGroupFailed()` and `GetLodGroupLoadError()`.
- **`ParticleRenderSource`**: Isolate missing/failed per-instance textures and meshes by skipping the failing CPU/GPU frame instance with a warning while keeping healthy instances rendering; preserve fatal `RendererError` for infrastructure violations (null resource source, invalid/duplicate views, malformed frame data).
- **`RecastModule`**: Register `collectAssetReferences` for `NavigationSubSystemConfig::navMeshAsset` so packaging/audit closure includes cooked navmeshes.

## Risks / Trade-offs

- **Risk**: Existing callers or tests relying on `LoadAsset(parent)` automatically populating `FindAsset(child)` will fail unless updated.
  → **Mitigation**: Audit all call sites across `engine/` and `plugins/` (only 2 legacy tests in `FrameworkTest` relied on implicit preloading; zero production features rely on it); migrate closure tests to `LoadAssetClosure` and run the full headless CTest suite.
- **Risk**: Switching `AsyncAssetSlot` to `LoadAssetAsync` means single-tick synchronous tests that never poll `PollWorldPreparation` or `Tick` after `OnAttachToWorld` may still see pending state.
  → **Mitigation**: Inspect and run `Audio.WorldTest`, `TerrainPluginTest`, `VegetationPluginTest`; ensure `Poll()` and `ConsumeIfReady()` resolve seamlessly once `ioPool` finishes, and fast-path cached `LOADED` hits immediately without waiting an extra tick when already resident in `AssetManager::FindAsset`.
