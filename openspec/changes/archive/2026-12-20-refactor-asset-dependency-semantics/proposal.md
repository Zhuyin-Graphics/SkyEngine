## Why

`AssetManager::LoadAsset` currently conflates static packaging/audit references (`SPRD v2` `header.dependencies`) with eager runtime recursive loading and all-or-nothing cascading failure. Because zero `AssetHandler::Load()` implementations read `depAssets` during deserialization while every runtime feature already manages its own typed child references and domain policies, this conflation causes four concrete failures: (1) a fast-fail vs slow-fail `depAssets` lifetime race introduced in `a14ceee8` (failing `FrameworkTest` on fast Apple Silicon CI), (2) `World` products eagerly preloading and immediately discarding every asset in all unloaded streaming cells, (3) `AssetManager` prematurely failing `Mesh`/`Material`/`LodGroup` before Aurora can apply `overrideMaterial`, skip inactive texture slots, or skip a single broken LOD level, and (4) duplicated loading/validation and inconsistent load policies across downstream consumers.

## What Changes

- **BREAKING**: Decouple `AssetManager::LoadAsset` / `LoadAssetAsync` from implicit recursive dependency loading and cascading parent failure. Single-asset loads decode only the requested product's own payload, bind lazy bulk ranges, and register static `SPRD v2` `header.dependencies` solely as reference metadata (for `ProductAudit`, packaging closure pruning, `AssetDependencyGraph`, hot-reload `reverseDeps`, and explicit closure loading).
- Introduce structured `AssetLoadError` on `AssetBase` and unify `LoadAsset` + `CompleteCookMember` onto one deterministic decode and atomic terminal-publication path (standalone `AssetLoadBarrier` synchronous completion before main-thread event broadcast, eliminating the fast-fail/slow-fail race, `LoadAssetOnDemand` slot-lock gap, and stale `reverseDeps` retention).
- Add explicit optional transitive closure loading (`AssetManager::LoadAssetClosure` / `LoadAssetClosureAsync` returning `AssetClosureResult`) with strict `AssetLoadPolicy` propagation, diamond deduplication, deterministic cycle detection, caller-owned strong pins, and per-node failure diagnostics.
- Align downstream consumers to explicit feature-layer responsibility boundaries:
  - `WorldAssetLoader`: loads only the `World` product itself (without preloading unloaded streaming cells) and reports `AssetLoadError`.
  - `AsyncAssetSlot` (`AudioSourceComponent`, `TerrainComponent`, `VegetationComponent`): switch to non-blocking `LoadAssetAsync` defaulting to `AssetLoadPolicy::ProductsOnly`, explicit type checks, and preserved error reporting.
  - `LodGroupComponent`: default to `ProductsOnly`, refresh cleanly on deserialization/attach/data-change, and expose explicit failure status.
  - `AuroraAssetViews`, `MaterialAsset`, `JoltPhysicsRenderModule`: validate `IsLoaded()` before reading deserialized `Data()`.
  - `ParticleRenderSource`: isolate single-instance missing/failed texture or mesh errors per instance instead of aborting all particle systems across all views.
  - `RecastModule` & `SandboxSceneDocument`: register `NavigationSubSystemConfig::navMeshAsset` in World asset reference collection and remove discarded weak-cache `LoadAsset(id)` trigger.
- Add a deterministic barrier-driven edge-case test suite covering fast/slow failure races, cancellation, retry-after-failure, concurrent coalescing, cycle/diamond closure topologies, policy propagation, hot-reload edge pruning, and feature-level boundary contracts.

## Capabilities

### New Capabilities

### Modified Capabilities
- `assets`: Decouple single-asset `LoadAsset`/`LoadAssetAsync` from implicit transitive loading, add `AssetLoadError` and atomic terminal completion invariants, prune stale hot-reload `reverseDeps`, and define explicit `LoadAssetClosure`/`LoadAssetClosureAsync` semantics.

## Impact

- `engine/framework`: `Asset.h/.cpp`, `AssetEvent.h`, `AssetExecutor.h` (`AssetLoadBarrier`), `AssetManager.h/.cpp`, `AssetProduct.cpp`, `AssetClosure.h/.cpp`, `AsyncAssetSlot.h`, `FrameworkTest`.
- `engine/content`: `WorldAssetLoader.cpp` and tests.
- `engine/aurora`: `LodGroupComponent.h`, `MaterialAsset.cpp`, `AuroraAssetViews.cpp`, tests.
- `engine/particle`: `ParticleRenderSource.cpp`, `ParticleRenderTest.cpp`.
- `engine/sandbox`: `SandboxSceneDocument.cpp`.
- `plugins/jolt`, `plugins/recast`, `engine/audio`, `plugins/terrain`, `plugins/vegetation`: consumer alignment and integration tests.
- `docs/features/asset-pipeline.md` and `openspec/specs/assets/spec.md` documentation updates.
