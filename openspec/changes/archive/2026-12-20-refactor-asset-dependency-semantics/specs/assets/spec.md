## ADDED Requirements

### Requirement: Single-asset runtime loads are decoupled from static reference closures
`AssetManager::LoadAsset` and `AssetManager::LoadAssetAsync` SHALL load, validate, and deserialize only the requested single product asset and bind its lazy bulk range. Declared `SPRD v2` `header.dependencies` SHALL be recorded on the loaded `AssetBase` as static reference metadata (for `ProductAudit`, packaging closure pruning, `BuildDependencyGraph`, hot-reload `reverseDeps`, and explicit closure loaders) and SHALL NOT trigger implicit recursive child loads or cascading parent failure during single-asset `LoadAsset` calls.

#### Scenario: Missing or broken referenced asset does not prevent loading parent product data
- **WHEN** product A declares product B in its `SPRD v2` header dependencies and product B is missing or fails deserialization
- **THEN** `AssetManager::LoadAsset(A, AssetLoadPolicy::ProductsOnly)` loads product A to `LOADED` with `A->GetDependencies()` containing B
- **AND** feature consumers decide independently whether to resolve B, use an override, skip an inactive reference, or fail

#### Scenario: Opening a streamed World does not preload unloaded streaming cell assets
- **WHEN** a cooked `World` product lists streaming cell actor assets in `assetRoots` / `header.dependencies` and an unloaded cell's asset is absent or invalid
- **THEN** loading the `World` product loads only `WorldAssetData` without preloading unloaded cell assets
- **AND** individual streaming cells load and fail independently upon activation

### Requirement: Explicit transitive closure loading
`AssetManager` SHALL provide explicit transitive closure loading APIs (`LoadAssetClosure` and `LoadAssetClosureAsync`) returning an `AssetClosureResult` that owns strong `AssetPtr` pins for every discovered asset in the closure, propagates the caller's `AssetLoadPolicy` strictly to all transitive nodes, deduplicates diamond-shared dependencies, detects dependency cycles deterministically without deadlocking, and reports per-node `AssetClosureFailure` records.

#### Scenario: Diamond dependency graph loads shared leaf once and reports leaf failure cleanly
- **WHEN** `LoadAssetClosure(A, AssetLoadPolicy::ProductsOnly)` runs on a diamond graph `A -> {B, C} -> D`
- **THEN** leaf `D` is decoded once, `AssetClosureResult` retains strong references for `{A, B, C, D}`, and if `D` fails `AssetClosureResult::failures` records `D` with its structured error

#### Scenario: Cyclic dependency closure fails deterministically without deadlock
- **WHEN** `LoadAssetClosure` runs on a self-cycle (`A -> A`), 2-node cycle (`A <-> B`), or 3-node cycle (`A -> B -> C -> A`), including under concurrent multi-threaded callers
- **THEN** `LoadAssetClosure` completes without deadlocking, sets `hasCycle = true`, and records `AssetLoadError::DependencyCycle`

#### Scenario: ProductsOnly closure never consults sources or triggers cooks
- **WHEN** `LoadAssetClosure(A, AssetLoadPolicy::ProductsOnly)` encounters a missing transitive dependency while an editor source catalog and cook runner are attached
- **THEN** no source catalog query or cook request is issued and the missing dependency is recorded in `AssetClosureResult::failures`

### Requirement: Structured load error and atomic terminal publication
`AssetBase` SHALL expose a structured `AssetLoadError` alongside `Status` using acquire/release atomic ordering. Both direct product loads (`LoadAsset`) and on-demand cook completions (`CompleteCookMember`) SHALL share a single decode and terminal-publication path that commits `loadError` and terminal `status`, completes the standalone `AssetLoadBarrier` synchronously, and then posts main-thread completion events (`OnAssetLoaded` and `OnAssetLoadFinished(status, error)`), ensuring every waiter or callback observes a consistent terminal state and ready wait handle.

#### Scenario: Fast failure and slow failure produce identical observable terminal state
- **WHEN** an asset load fails either synchronously/immediately or after asynchronous blocking
- **THEN** `GetStatus()` is `FAILED`, `GetLoadError()` reports the exact failure category, `GetWaitHandle()` is ready, and completion listeners receive exactly one notification

#### Scenario: Completion callback observes ready wait handle and allows immediate retry
- **WHEN** a main-thread listener handles `OnAssetLoadFinished` for a failed asset and immediately invokes `LoadAsset(uuid)`
- **THEN** the wait handle of the failed instance is already ready and the retry creates a fresh instance without deadlocking

### Requirement: Reverse dependency invalidation edges stay pruned
`AssetManager` SHALL track registered forward dependency edges alongside `reverseDeps` so that publishing or loading a revised product with an updated dependency list, or removing a product from writable bundles, prunes obsolete `reverseDeps` edges and prevents stale hot-reload invalidations.

#### Scenario: Changing a product's dependencies stops invalidation from the removed dependency
- **WHEN** product A is updated from depending on B to depending on C, and B is subsequently republished
- **THEN** `NotifyProductsChanged` does NOT mark A as affected or evict A from the cache

## MODIFIED Requirements

### Requirement: Concurrency safety for load and cook
`AssetManager` SHALL coalesce concurrent header loads per UUID using non-blocking per-UUID `InFlightLoad` slots (released via RAII before async decode dispatch or on-demand cook submission, without recursive orchestration locks), allowing distinct UUIDs to perform `ioPool` reads in parallel. When an `AllowCook` load misses in product bundles, `AssetManager` SHALL register the `LOADING` placeholder and pending cook entry atomically before releasing the per-UUID load slot, and SHALL release the slot lock prior to invoking `ICookRunner` or `AssetBuilderManager` so synchronous cook callbacks cannot deadlock. `AssetManager` SHALL assign `AssetBase::dependencies` under `slotMutex` to prevent races with `BuildDependencyGraph`, and SHALL publish product mutations through `ProductChangeFeed` (`ConsumeProductChanges` reading `productChangeSerial` under `slotMutex`).

#### Scenario: Concurrent loads of independent UUIDs execute I/O in parallel
- **WHEN** multiple threads call `LoadAsset` or `LoadAssetAsync` for distinct UUIDs
- **THEN** their header reads execute concurrently without blocking on a single global recursive lock

#### Scenario: Concurrent loads of the same UUID coalesce into a single decode
- **WHEN** multiple threads concurrently call `LoadAsset` for the same UUID (including concurrent retry after `FAILED`)
- **THEN** they coalesce cleanly without corrupting cache state and return valid instances

#### Scenario: On-demand cook races safely with concurrent product publication
- **WHEN** one thread enters `AllowCook` for a missing UUID while another thread publishes the product
- **THEN** slot registration and publication do not corrupt the cache or strand waiters indefinitely

### Requirement: Dependency data provenance
Offline product auditing (`AssetTool --audit-products`), package closure pruning, `AssetManager::BuildDependencyGraph`, hot-reload invalidation (`reverseDeps`), and explicit closure loaders (`LoadAssetClosure`) SHALL read static dependency UUID lists from `SPRD v2` product headers and resolve paths through binary `product.idx` without touching authoring sources.

#### Scenario: Explicit closure traversal resolves transitive dependencies solely from cooked products
- **WHEN** `LoadAssetClosure` or `ProductAudit` traverses a cooked product header listing dependency UUIDs in `ProductsOnly` mode
- **THEN** all transitive dependencies are resolved solely from mounted product bundles and `product.idx` without consulting authoring sources
