## 1. Core & Framework Asset Layer Refactor

- [x] 1.1 Replace the empty-callable `TaskNode` barrier in `AssetExecutor` with a standalone idempotent `AssetLoadBarrier` (`std::promise<void>` + `std::shared_future<void>`) and remove `TaskNode` coupling from `AssetBase`
- [x] 1.2 Add `AssetLoadError` (with exclusive `END` sentinel) and acquire/release status/error accessors to `AssetBase`, plus `OnAssetLoadFinished(Status, AssetLoadError)` to `IAssetEvent`
- [x] 1.3 Decouple `AssetManager::LoadAsset` / `LoadAssetAsync` from implicit recursive dependency loading, unify decode/completion across `LoadAsset` and `CompleteCookMember`, close the `AllowCook` slot-lock registration race, and add paired forward-edge pruning for `reverseDeps`
- [x] 1.4 Implement explicit `AssetManager::LoadAssetClosure` and `LoadAssetClosureAsync` (`AssetClosure.h/.cpp`) with strong pins, strict policy propagation, diamond deduplication, deterministic cycle detection, and per-node error diagnostics

## 2. Downstream Feature Consumer Alignment

- [x] 2.1 Update `WorldAssetLoader` to report structured `AssetLoadError` and rely on single-asset `World` loading without streaming-cell preloads
- [x] 2.2 Upgrade `AsyncAssetSlot` (`AudioSourceComponent`, `TerrainComponent`, `VegetationComponent`) to non-blocking `LoadAssetAsync` defaulting to `ProductsOnly`, explicit type checks, and preserved failure diagnostics
- [x] 2.3 Align `LodGroupComponent` (default `ProductsOnly`, refresh on deserialization/attach/data-change, explicit failed state)
- [x] 2.4 Add missing `IsLoaded()` / validity checks in `AuroraAssetViews`, `MaterialAsset`, and `JoltPhysicsRenderModule`
- [x] 2.5 Isolate single-instance missing/failed texture or mesh errors per instance in `ParticleRenderSource` while keeping fatal errors for infrastructure failures
- [x] 2.6 Register `NavigationSubSystemConfig::navMeshAsset` in `RecastModule` `collectAssetReferences` and remove discarded weak-cache `LoadAsset(id)` call in `SandboxSceneDocument`

## 3. Deterministic Edge-Case Tests & Documentation

- [x] 3.1 Migrate legacy recursive-load expectations in `AssetManagerTest` / `AssetProductTest` and add deterministic barrier-synchronized unit tests covering fast/slow failure races, cancellation, retry-after-failure, callback retry, concurrent coalescing, cycle/diamond closures, policy propagation, on-demand/save races, hot-reload edge pruning, and stress fuzzing
- [x] 3.2 Add feature-level boundary integration tests (streamed World with broken cell asset, Aurora `overrideMaterial` with missing default material, inactive missing texture, `LodGroupComponent` load/failure, `ParticleRenderSource` instance isolation, `RecastModule` navmesh root collection, `AsyncAssetSlot` async/error handling)
- [x] 3.3 Update `docs/features/asset-pipeline.md` and validate `openspec validate refactor-asset-dependency-semantics --strict`
- [x] 3.4 Build and verify full headless CTest suite plus Python contract tests
