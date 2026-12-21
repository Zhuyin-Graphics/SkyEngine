---
title: "Asset Pipeline"
description: "Source identities, the mounted source namespace, product bundles, loading, cook configuration and the dependency graph."
module: "framework"
updated: "2026-12-21"
---

## Overview

The asset pipeline separates **source assets** (authoring files) from **product assets** (cooked outputs). References to
assets are always `Uuid`; the pipeline resolves a stable identity once, cooks sources into per-platform products, and
loads only products at runtime and in the editor.

Two planes participate:

- **Authoring plane** (`AssetDataBase`): source catalog, manifests, mutation, build entry. Editor/build only.
- **Loading plane** (`AssetManager`): product bundles, product index, deserialization. Editor and runtime.

The loader never reads source data; it only queries a narrow source-catalog interface to decide whether to cook.

## Source identity: `assets.jsonl`

Each physical source directory (per mount) carries an `assets.jsonl` manifest committed to version control:

```jsonl
{"file":"rock.png","id":"3f9a1c2e-4b8d-4a11-a1b2-2f6e9c0d8e77","cook":{"targets":["pc_bc"]}}
{"file":"wood.png","id":"0a1b2c3d-4e5f-6789-abcd-ef0123456789"}
```

- JSON Lines: one JSON object per line, sorted by `file`, UTF-8 / LF. One object per line keeps merges line-based.
- `file` is the directory-scoped key; `id` is the stable `Uuid`; `cook` is the optional asset cook block.
- `AssetDataBase::RegisterAsset` resolves the UUID from the manifest (a hit wins), seeds a legacy value when
  migrating, or generates `Uuid::Create()` for a new asset. Source files with no manifest entry get a fresh identity.
- `AssetIndexFile` / `AssetIndexFileCache` implement parse/serialize, atomic save (temp + rename) and a parsed cache.

## Mounted source namespace

Source roots are ordered mounts composed in a `MultiFileSystem`:

- **workspace** (writable) is mounted first; **engine** (read-only) second; custom/pak/DLC add more.
- The asset key is a single logical `FilePath path`; earlier mounts shadow later ones.
- Manifests are per physical directory per mount; resolving a logical path reads the owning mount's manifest.

## Asset type identity

The type is a single `AssetTypeId` string shared by the builder registry, the handler registry and the product header.

- Source side: `AssetDataBase::QueryType(ext)` derives the type from the file extension via `AssetBuilderManager`.
- Product side: the product header records the type; the loader selects the handler by it.
- No `category` is persisted on the source record.

## Product bundles and layout

```
<workspace>/
|-- assets/                     # source tree (mounts; each dir has assets.jsonl)
`-- products/
    |-- common/                 # cross-platform bundle
    |   |-- product.idx         # binary SPDI v1 index (canonical path -> Uuid)
    |   `-- 3f/3f9a1c2e-....bin # binary SPRD v2 product (64B prefix + header + bulk)
    `-- tex_pc/                 # platform bundle
        |-- product.idx
        `-- ...
```

- Product payloads are `<uuid[0:2]>/<uuid>.bin`, keyed by UUID; the `SPRD v2` envelope stores a fixed 64-byte prefix
  with separate header and bulk sizes/checksums, followed by an optionally LZ4-compressed header (type, dependencies,
  typed metadata) and a raw bulk section.
- `ProductIndex` (`product.idx`, binary `SPDI v1`) maps canonical logical paths (`/` separators) to UUIDs using a
  32-byte header, FNV-1a64-sorted entry table, flat string table, and body checksum. Runtime `Find()` performs
  lock-free `O(log N)` binary search directly on the validated buffer. It is platform-independent; only bundle
  membership varies by cook target / distribution.

## Two-level path resolution

`AssetManager::LoadAssetFromPath` resolves a path to a UUID:

1. **Product index** (level 1, shipped): merged across all added bundles.
2. **Source catalog** (`ISourceCatalog`, level 2, editor only): `ResolvePath` / `Exists` / `GetType` / `GetTarget` /
   `GetSourcePath`, backed by `AssetDataBase`; the runtime injects an empty catalog.

## Loading, dependency decoupling, and on-demand cook

`AssetManager::LoadAsset(uuid, policy, outError)` and `LoadAssetAsync(uuid, policy)` load **only the requested
single asset**. `SPRD` `header.dependencies` remain pure static reference metadata (for `ProductAudit`, packaging
closure traversal, `BuildDependencyGraph`, hot-reload `reverseDeps`, and explicit closure loading); a single-asset load
never implicitly loads dependencies or cascades a missing/corrupt child product into parent failure.

1. **Product exists** -> read and validate the 64-byte `SPRD v2` prefix + header via positional `IFile::ReadRange` on
   `ioPool` (coalesced per UUID through `InFlightLoad` slots), then deserialize the requested asset on `loaderPool` and
   bind lazy bulk access (`ReadBulk` / `ReadBulkAsync` / `ReleaseBulk`). Sibling or child references remain plain
   `Uuid` / `AssetRef<T>` fields for each domain consumer to load lazily or skip (e.g. overridden materials, inactive
   textures, out-of-range streaming cells).
2. **Product missing + source exists** (`AssetLoadPolicy::AllowCook`, editor) -> create the typed asset placeholder,
   return it in **LOADING**, and schedule an in-process cook on the dedicated `cookPool` (coalesced per UUID/owner under
   the slot lock so synchronous completions cannot race). On success the asset decodes and becomes **LOADED**; on
   failure it becomes **FAILED** with a structured `AssetLoadError`, and a later load re-attempts.
3. **Product missing + no source / `ProductsOnly`** -> immediate error (`AssetLoadError::MissingProduct`), no cook is
   started.

Every failed load records an `AssetLoadError` (accessible via `AssetBase::GetLoadError()`, `outError`,
`AssetLoadRequest::GetError()`, and `IAssetEvent::OnAssetLoadFinished(status, error)`). Terminal publication writes
`loadError`, publishes `status` with release semantics, synchronously completes the load barrier so
`BlockUntilLoaded()` / `IsReady()` observers immediately see the terminal status/error, and posts main-thread
callbacks (`OnAssetLoaded` + `OnAssetLoadFinished`). `BlockUntilLoaded` must not be called from the executor's `ioPool`,
`loaderPool`, or `cookPool` threads.

### Explicit closure loading

Callers that genuinely require a full transitive graph before proceeding (such as preloading bundles, editor preview
preflight, or export validation) use `AssetManager::LoadAssetClosure(rootUuid, policy)` /
`LoadAssetClosureAsync(rootUuid, policy)`:

- Walks `header.dependencies` depth-first with sibling prefetch, diamond deduplication, and deterministic cycle
  detection (`AssetLoadError::DependencyCycle`, `AssetClosureResult::hasCycle`), honoring the caller's
  `AssetLoadPolicy` at every node.
- Strongly pins every visited asset in `AssetClosureResult::assets` so weak cache entries stay alive for the lifetime
  of the result.
- Reports structured per-node failures (`AssetClosureResult::failures`, `Succeeded()`, `Find()`), allowing callers to
  inspect exact failed UUIDs and reasons while retaining loaded nodes.

## Cook configuration (`Target x Bundle`) and incremental `CookCache`

`CookConfig` orthogonally separates **targets** (platform / quality tier, with optional `extends` inheritance and
per-domain `domainSettings`) from **bundles** (output directories):

- Project-level `configs/asset_cook.jsonc` or `configs/asset_build_presets.json` (JSONC): `platforms` (platform -> target),
  `targets` (target -> `bundle`, optional `extends`, and per-domain `domainSettings`), `bundles`, `presets`, and
  `distributions` (export-preset name -> bundles) for packaging. Quality tiers use **distinct bundle names**
  (e.g. `tex_low` vs `tex_hd`) so a shipped package never mixes tiers under one asset UUID (the runtime resolves an asset
  from the first bundle that has it).
- Asset-level `cook` block in `assets.jsonl`: `targets`, per-target `settings` overrides, and a free-form `user` block.
- Effective target settings = target `domainSettings` (after `extends` inheritance) overlaid with per-asset
  `cook.settings[target]`, defaulting to the primary bundle `common`.

`CookCache` provides versioned SHA-256 incremental cooking, cross-target portable reuse, and orphan reclamation:

- **SHA-256 `CookKey`**: length-prefixed hash over `sourceUuid`, builder ID & version, platform-dependency flag, target,
  effective settings, source bytes, builder-declared additional inputs (`CollectAdditionalInputFiles`), and direct
  dependency cook keys.
- **Per-`(target, bundle)` state**: persisted atomically under `<workspace>/cache/cook_state/<target>_<bundle>.cookstate`.
  `CanSkip` skips cooking when the recorded `cookKey` matches and every recorded product passes a fast 64-byte `SPRD v2`
  header check.
- **Portable object reuse**: platform-independent (`!IsPlatformDependent()`) products are stored under
  `<workspace>/cache/cook_objects/` and reused across targets via hardlink or atomic copy.
- **Orphan GC**: `ReclaimOrphanProducts` removes unreferenced `<xx>/<uuid>.bin` files and prunes stale `product.idx`
  entries across targeted bundles.

## Dependency graph

`IAssetDependencyProvider` exposes forward `Dependencies`, reverse `Dependents` (by inversion) and full-graph
iteration. `AssetDependencyGraph` is the concrete store. Forward edges come from product headers at runtime and from
`AssetSourceInfo::dependencies` in the editor; dependencies are not stored in `assets.jsonl` or `product.idx`.
At runtime, `AssetManager` maintains paired forward and reverse dependency edge maps updated on load, product
publication, and product removal so hot-reload notifications (`GetReverseDependencies`) never retain stale edges after
dependencies change or products are deleted.

## World asset roots and package audit

A World lists its shipped asset roots explicitly in `assetRoots`:

```json
{"actors": [], "assetRoots": [
  {"uuid": "...", "type": "AuroraMesh"},
  {"uuid": "...", "type": "AuroraSkin"},
  {"uuid": "...", "type": "AuroraSkeleton"},
  {"uuid": "...", "type": "AnimationGraph"}
]}
```

- `package_project.py` collects these roots (plus ordinary asset references) and writes
  `products/asset-roots.json` next to the bundles. A World without `assetRoots` is a legacy format: re-save it
  instead of inferring Mesh -> Skin/Skeleton edges.
- `AssetTool --audit-products <asset-roots.json>` loads only the staged products and verifies the full dependency
  closure (mesh, skin, skeleton, clip, graph, material, image) without sources or a cook. Type mismatches, corrupt
  product payloads, missing dependencies and unknown bundles fail the audit.
- The audit and cook invocations accept script-style arguments (`--group value`, no program name); `AssetTool`
  pads the cxxopts program slot when the first argument already starts with `-`.

## Generated products and checked publication

The source catalog records generated products with stable source-local keys, UUIDs, types and their owner source.
Recook and source moves preserve matching identities; copies allocate independent identities. Child dependencies
retain the child UUID while cook requests resolve the actual source owner. Requests for children of one source
coalesce per target, and each waiter fails if its requested product was removed or not produced.

Runtime products use only `<bundle>/<uuid[0:2]>/<uuid>.bin` encoded by `ProductCodec` (`SPRD v2`). A fixed 64-byte
little-endian prefix stores magic `0x44525053` (`SPRD`), version `2`, flags (optional LZ4 header compression), codec ID,
UUID, `headerSize`, FNV-1a64 `headerChecksum`, `bulkSize`, and FNV-1a64 `bulkChecksum`. The header section contains the
asset type, UUID dependencies, and typed metadata; the raw bulk section follows immediately so runtime header loads
validate and read only prefix + header via `IFile::ReadRange` without touching bulk bytes. `InspectProduct` /
`VerifyFullProduct` additionally streams and validates `bulkChecksum`. Loading and inspection reject invalid version,
identity, length, or checksum before accepting content.

`SaveAsset`, `SaveProducts`, and `SaveProductData` return `ProductStatus`. All batch inputs are encoded/validated and
temporary files are staged outside locks and verified via `WriteFileExclusive` + `GetSize()` before atomic per-file
replacement. Failure before replacement leaves destinations untouched. A partial replacement or `product.idx` failure
invalidates the affected batch and propagates failure through cook/package; it does not promise restoration of the
previous complete batch. Checked cleanup errors remain failures. No runtime ProductGroup, owner manifest or generation
directory is used.

A later load after a successful save creates a fresh immutable object with `GetInstanceId()` / `GetRevision()`,
broadcasts `OnAssetReload`, and records the UUID in `AssetManager`'s bounded `ProductChangeFeed`
(`ConsumeProductChanges`) for targeted consumer cache invalidation (e.g. `SceneAssetSource::Refresh()`). Retained
objects keep their active CPU data and already-bound bulk stream/bytes (pinned before replacement). Bulk reads do not
reopen the UUID path to select a newer file. Existing GPU leases/pins still determine submitted resource retirement.
`LoadAsset(..., AssetLoadPolicy::ProductsOnly)` never starts cook; `InspectProduct` returns checked type,
dependencies, formatVersion, header/bulk checksums, and payload without loading dependencies or mutating the asset cache.

Format changes do not provide dual readers or automatic product migration; clear old product bundles and recook all
required bundles via `AssetTool --cook-all`. Stable source UUIDs in `assets.jsonl` and generated child identities remain
the authoring contracts.

## Async execution

`AssetExecutor` owns three `sky::ThreadPool` instances with split atomic task counters (`activeLoadTasks`,
`activeCookTasks`):

- **`ioPool`**: positional header/bulk reads (`SubmitIoTask`) and `LoadAssetClosureAsync` traversal, so disk I/O or
  closure waits never starve deserialization or calling threads.
- **`loaderPool`**: single-asset deserialization and non-cook saves (`PushSavingTask`).
- **`cookPool`** (lazily started, destroyed first on teardown): in-process editor/offline cooking (`PushCookTask`), so a
  cook never occupies an I/O or loader worker and runtime builds that never cook spawn zero cook threads.

Single-asset completion uses a standalone idempotent `AssetLoadBarrier` (`std::promise<void>` +
`std::shared_future<void>`, decoupled from `ThreadPool::TaskNode`), so load barriers resolve synchronously without an
extra thread-pool hop. `Framework`'s public headers do not expose taskflow.

## Source-asset mutation

`AssetDataBase` provides copy-on-write (COW) framework mutation APIs (wired into `AssetMutationService` in the editor):

- `MoveAsset(from, to)` keeps the UUID, relocates the manifest entry, and cleans stale writable bundle `.bin` / `product.idx` entries.
- `DuplicateAsset(from, to)` locks the source directory, copies the file, and assigns a new UUID.
- `RemoveAsset(id)` / `DeleteAsset(id)` removes the manifest entry (and file for `DeleteAsset`) and cleans writable bundle products.

## Runtime product index (`SPDI v1`)

At runtime the only lookup table is the per-bundle binary **`product.idx`** (`SPDI v1`, magic `0x49445053`, 32-byte
header + FNV-1a64-sorted 32-byte entry table + flat string table + body checksum); the source tree and `assets.jsonl`
manifests are absent.

- **Register bundles**: `AssetManager::AddAssetProductBundle(new AssetProductBundle(bundleFs, bundleKey))`
  (unifying loose directory bundles and `PackageFileSystem` `.pkg` bundles). Per-bundle `ProductIndex` snapshots are
  cached by `ProductIndexCache`; `RefreshProductIndex()` reloads `product.idx` without evicting unrelated cached assets.
- **Product paths**: `<bundleFs>/<uuid[0:2]>/<uuid>.bin`; each file carries the checked `SPRD v2` prefix/header/bulk envelope.
- **By path**: `LoadAssetFromPath(path)` -> `NormalizeLogicalPath(path)` -> `ProductIndex::Find()` (`O(log N)` binary search) -> `LoadAsset(uuid)`.
- **By UUID**: `LoadAsset(uuid)` validates the `SPRD v2` prefix + header via `ReadRange`, deserializes the typed header
  (with optional LZ4 decompression via `CompressionManager`), and binds lazy bulk access.
- Runtime sets **no source catalog**, so there is no path fallback beyond `product.idx`; a miss fails.

## Source identity and legacy migration

Per-directory **`assets.jsonl`** (JSON Lines `{"file","id"[,"cook"]}`, sorted, committed) is the **sole identity
authority**; the legacy `assets.db` cache has been removed.

Because historical engine assets derived identities from `(bundle, path)`, the one-shot migration **reproduces the legacy
UUID exactly**:

```cpp
// legacy: Uuid::CreateWithSeed(HashCombine32(bundle, Fnv1a32(path)))
// legacy SourceAssetBundle ordinals: INVALID=0, ENGINE=1, WORKSPACE=2
uint32_t hash = 0;
HashCombine32(hash, bundle);          // mount -> legacy role (engine -> ENGINE, else WORKSPACE)
HashCombine32(hash, Fnv1a32(path));
uuid = Uuid::CreateWithSeed(hash);
```

- `AssetDataBase::MigrateLegacyIdentity()` scans every healthy writable mount directory (builder-known extensions
  **plus `.world`**) and seeds each directory manifest with the legacy UUID. Existing manifest entries win, so it is
  **idempotent**; only directories containing assets get a manifest.
- Entry point: `AssetTool --project <dir> --engine <dir> --migrate` (one-shot, then exits).

## Key types

| Type | Role |
|---|---|
| `AssetDataBase` | Single-authority COW source catalog, `assets.jsonl` manifests, mutation, build entry |
| `ISourceCatalog` | Narrow editor-side query interface used by the loader |
| `AssetIndexFile` / `AssetIndexFileCache` | Generic keyed JSON-Lines index file + parsed cache (backs `assets.jsonl`) |
| `ProductIndex` / `ProductIndexCache` | Binary `SPDI v1` runtime product index (`product.idx`) + thread-safe snapshot cache |
| `ProductCodec` | Stateless `SPRD v2` 64-byte prefix + split header/bulk encoder and verifier |
| `AssetRef<T>` | Typed serializable asset reference wrapper around `Uuid` |
| `AssetManager` | Product bundles, binary product index lookups, single-asset & closure loading, change feed |
| `AssetClosureRequest` / `AssetClosureResult` | Explicit transitive dependency closure loading, strong pins and per-node failure reporting |
| `AssetLoadError` | Structured single-asset and closure load error taxonomy |
| `CookConfig` | Orthogonal `Target x Bundle` cook configuration (`extends` inheritance + per-asset overrides) |
| `CookCache` | SHA-256 incremental cook cache, portable cross-target object reuse, orphan product GC |
| `AssetDependencyGraph` | Forward/reverse dependency queries |
| `AssetExecutor` | Three-pool executor (`ioPool`, `loaderPool`, lazily-started `cookPool`) |

## Packaging

A shipped game package contains the **cooked product bundles** for the target platform (`product.idx` +
`<uuid>.bin` payloads, under `common/` and `tex_*`/platform bundles) plus the engine and game modules. It does
**not** contain the raw `assets/` source files, and the runtime has no source catalog: it resolves every asset
from product bundles only. Packaging therefore runs the headless batch cook for the project's sources with that
platform's `CookConfig` target and ships the resulting bundles. Running from a project directory (`--project <dir>`)
reads `assets/` and cooks on demand in the editor — that is a development convenience, not the shipping layout.

A package ships only the **distribution's** selected bundles (export preset `bundles`, else the cook config's
`distributions` entry): `python/package_project.py` runs the stateless wave-parallel batch cook
(`AssetTool --cook-all --target <t> --bundles <b1,b2>`), prunes staged `.bin` files and binary `product.idx` entries
to the reachable dependency closure, stages the bundles under `products/` (Android → APK `assets/products/`;
HarmonyOS → `resources/rawfile/products/`; desktop/iOS → next to the launcher), and writes a `products/bundles.json`
manifest. The runtime reads that manifest (`GameApplication`) and mounts exactly the listed bundles, falling back to
`common` when it is absent.

### Packed runtime (`assetPackaging: pkg`)

An export preset may set `assetPackaging: "pkg"` to ship the staged `configs/` and `products/` as read-only
`resourceNNN.pkg` volumes instead of loose files. Packaging packs in canonical path order and splits volumes at
`assetPackagingVolumeBytes` (0 = a single volume): a file never spans volumes, and a file larger than the limit gets
its own volume. `resource.meta` (JSON) at the bundle root lists `formatVersion`, `packageId`, `volumeCount`, and the
volumes; it is the fixed-path discovery entry (needed on Android, where directory enumeration is unavailable).
`Platform::GetBundleFileSystem()` reads `resource.meta` (and optional `shader.meta`) and mounts all volumes into one
O(1) `PackageFileSystem` index (supporting positional `ReadRange`), so the runtime keeps using the same logical paths
and binary `product.idx` lookups. Only non-development builds are packed; `--project`/`SKY_DEVELOP` stay loose. On
Android the volumes stay in `assets/` (not `lib/<abi>/`) and Gradle disables compression for `pkg`/`meta` so `AAsset`
random access works; HarmonyOS mounts them from `resources/rawfile/`. Packing itself is platform-independent. On Linux
`Aurora.Cook` runs material/lodgroup/skeleton, mesh (assimp + meshoptimizer), and image cookers; Linux image cook uses
ASTC (`tex_mobile`), while BC7 via `ispc_texcomp` is not built on Linux yet.

`shaderCachePackaging` controls where the cooked shader products go: `embedded` (default) keeps
`products/shaders/` in the resource volumes; `separate` emits a second group `shader.meta` + `shaderNNN.pkg` and
excludes `products/shaders/` from the resource group. Both groups use the same `assetPackagingVolumeBytes` limit and
are mounted together, so the shader cache can be replaced or shipped independently of the asset volumes.

## Cook execution modes

- **Editor in-process cook**: `AssetCookService` dispatches `RequestCook` / `RequestCookAll` preparation and execution
  onto `AssetExecutor`'s dedicated `cookPool` off the UI thread, publishing completion on `ThreadRole::Main` via
  `IAssetEvent::OnAssetBuildFinished` and updating `AssetManager`'s product change feed. The historical persistent
  out-of-process `AssetTool` IPC worker (`asset-cook-ipc`) has been retired.
- **Headless CLI (`AssetTool`)**: `tools/asset_tool` runs as a stateless wave-parallel batch CLI supporting
  `--cook-all`, `--cook-ids`, `--target` / `--platform`, `--bundles`, `--export-scene`, `--audit-products`, and
  `--migrate`.

## Limitations

- Engine assets without a committed `assets.jsonl` entry fall back to path-derived identity during mount scans.
- On Linux, BC7 texture compression via `ispc_texcomp` is unavailable; Linux texture cook uses ASTC (`tex_mobile`).
