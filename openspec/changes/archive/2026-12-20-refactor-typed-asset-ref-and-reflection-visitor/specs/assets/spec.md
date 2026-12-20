## MODIFIED Requirements

### Requirement: Checked `SPRD v2` Products, Binary `SPDI v1` Indexes & Concurrent Three-Pool Loading

Runtime asset loading (`AssetLoadPolicy::ProductsOnly`) SHALL read exclusively from mounted `AssetProductBundle`s with UUID-only payload references and lock-free `O(log N)` binary `SPDI v1` `product.idx` lookup (rejecting ambiguous cross-bundle paths, pruning stale UUID mappings on `Upsert`, and refusing to cache or overwrite corrupt `product.idx`). Cooked products SHALL use `SPRD v2` (64-byte fixed prefix, bounded optional LZ4 header decompressed via Framework built-in `CompressionManager`/`ICompressor` under `SKY_BUILD_COMPRESSION`, and lazy raw bulk via `ReadRange`, `BindProductBulk`/`ReadBulkAsync`/`PinBulkForReload`, staged lock-free `PublishProducts` honoring `AssetPublicationGuard`, `OnAssetReload`, and `ProductChangeFeed`). One canonical `AssetTypeId` SHALL unify `AssetTraits<T>` (including `AssetTraits<AssetTag<"...">>`, exposed at runtime via `GetAssetRefInfo(info)->assetType`), builder `QueryType`, handler registry, and product header `type`, replacing untyped `Uuid` + `SET_ASSET_TYPE` / `CommonPropertyKey::ASSET_TYPE` tags. `AssetExecutor` SHALL separate `ioPool`, `loaderPool`, and lazy `cookPool` (never spawned in shipped runtime; `WaitForLoads()` draining `activeLoadTasks` safely from `cookPool`), coalesce concurrent loads per UUID via non-blocking RAII `InFlightLoad` slots (registering `LOADING` placeholders and pending cooks atomically before releasing slot locks prior to invoking `ICookRunner`/`AssetBuilderManager` so `AllowCook` cannot deadlock or race with concurrent publication), marshal events to the main thread while resolving `BlockUntilLoaded` on worker threads, and report individual terminal results for coalesced generated-child cooks.

#### Scenario: Concurrent SPRD v2 loading, lazy bulk hot-reload, and deadlock-free AllowCook

- **WHEN** distinct or identical UUIDs load concurrently under `ProductsOnly`, an active asset calls `ReadBulkAsync` during hot-reload, or `AllowCook` triggers an on-demand cook racing with concurrent product publication
- **THEN** header reads skip bulk payloads and run in parallel without spawning `cookPool`, same-UUID loads coalesce cleanly, pinned bulk handles complete across reload, and worker-thread completion resolves `BlockUntilLoaded` without deadlocking or stranding waiters

#### Scenario: Typed AssetRef matches handler and product header type

- **WHEN** a reflected struct declares an `AssetRef<T>` or `TaggedAssetRef<"...">` member
- **THEN** `GetAssetRefInfo(info)->assetType` SHALL equal the `AssetTypeId` registered in `AssetTraits<T>::ASSET_TYPE` and written into cooked product headers, so dependency collection, world validation, editor selection, and MCP schemas all agree without duplicating string tags

## ADDED Requirements

### Requirement: Typed AssetRef loading and async slot integration

`engine/framework/include/framework/asset/AssetRef.h` SHALL unify `AssetTraits<T>` across concrete asset types and `AssetTag<"...">` tags with zero bridge boilerplate. `AssetManager` SHALL provide typed overloads `LoadAsset(const AssetRef<T> &, ...)`, `LoadAssetAsync(const AssetRef<T> &, ...)`, and `FindAsset(const AssetRef<T> &)` returning typed `std::shared_ptr<Asset<T>>` (or async request handles), and `AsyncAssetSlot<T>` SHALL accept `const AssetRef<T> &` in `Prepare`, `Poll`, and `Request` alongside existing `Uuid` overloads so callers cannot accidentally pass a mismatched asset type at compile time.

#### Scenario: AssetTraits automatically enables AssetRef<T>
- **WHEN** an asset type `AudioClip` specializes `AssetTraits<AudioClip>::ASSET_TYPE` and includes `<framework/asset/AssetRef.h>`
- **THEN** `AssetRef<AudioClip>` SHALL compile and report `AssetRef<AudioClip>::AssetType() == AssetTraits<AudioClip>::ASSET_TYPE` with zero extra trait specialization

#### Scenario: Typed AssetManager and AsyncAssetSlot reject wrong asset types at compile time
- **WHEN** code calls `AssetManager::Get()->LoadAsset(clipRef)` or `audioSlot.Prepare(clipRef, error)` with `AssetRef<AudioClip>` versus `AssetRef<Mesh>`
- **THEN** the matching `AssetRef<AudioClip>` overload SHALL compile and validate the loaded product type, while passing `AssetRef<Mesh>` to `AsyncAssetSlot<AudioClip>` SHALL be rejected at compile time
