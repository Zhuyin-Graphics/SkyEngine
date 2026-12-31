---
title: "Asset Pipeline"
description: "Source identities, the mounted source namespace, Asset System V3 product catalogs, loading, cook configuration, DDC, and SKYPGK2 packaging."
module: "framework"
updated: "2026-12-24"
---

## Overview

The asset pipeline separates **source assets** (authoring files) from **product assets** (cooked outputs). References to
assets are always `Uuid`; the pipeline resolves a stable identity once, cooks sources into per-target binary products, and
loads only products at runtime and in the editor.

Two planes participate:

- **Authoring plane** (`AssetDataBase`): source catalog, manifests, mutation, build entry. Editor and build tools only.
- **Loading plane** (`AssetManager`): product bundles, `SCAT v1` catalog, deserialization, bulk I/O. Editor and runtime.

The loader never reads source data; it only queries a narrow source-catalog interface (`ISourceCatalog`) to decide whether
to trigger an on-demand cook in editor workflows.

## Source identity: `assets.jsonl`

Each physical source directory (per mount) carries an `assets.jsonl` manifest committed to version control:

```jsonl
{"file":"rock.png","id":"3f9a1c2e-4b8d-4a11-a1b2-2f6e9c0d8e77","cook":{"targets":["android"]}}
{"file":"wood.png","id":"0a1b2c3d-4e5f-6789-abcd-ef0123456789"}
```

- JSON Lines: one JSON object per line, sorted by `file`, UTF-8 / LF. One object per line keeps merges line-based.
- `file` is the directory-scoped key; `id` is the stable `Uuid`; `cook` is the optional asset cook override block.
- `AssetDataBase::RegisterAsset` resolves the UUID from the manifest (a hit wins) or generates `Uuid::Create()` for a new
  asset.
- `AssetIndexFile` / `AssetIndexFileCache` implement parse/serialize, atomic save (temp + rename) and a parsed cache.

## Mounted source namespace

Source roots are ordered mounts composed in a `MultiFileSystem`:

- **workspace** (writable) is mounted first; **engine** (read-only) second; custom/pak/DLC mounts add more.
- The asset key is a single logical `FilePath path`; earlier mounts shadow later ones.
- Manifests are per physical directory per mount; resolving a logical path reads the owning mount's manifest.

## Asset type identity

The type is a single `AssetTypeId` string shared by the builder registry, the handler registry and the product header.

- Source side: `AssetDataBase::QueryType(ext)` derives the type from the file extension via `AssetBuilderManager`.
- Product side: the `SPRD v3` header and `SCAT v1` catalog record the type; the loader selects the handler by it.
- No `category` is persisted on the source record.

## Product catalog and workspace layout

```
<workspace>/
|-- assets/                        # source tree (mounts; each dir has assets.jsonl)
|-- configs/
|   `-- cook_targets.jsonc         # reflected target definitions + extends inheritance
|-- cache/
|   |-- ddc/v1/                    # content-addressed AssetDdc (SHA-256 cook keys + blobs)
|   `-- shaders/                   # content-addressed ShaderCookTool DDC
`-- Intermediate/
    |-- cooked/<target>/           # single per-target flat product directory
    |   |-- catalog.bin            # binary SCAT v1 catalog (paths, types, chunks, deps, sizes)
    |   `-- 3f/3f9a1c2e-....bin    # binary SPRD v3 product (64B prefix + header + bulk)
    `-- shaders/<distribution>/    # compiled shader distribution (distribution.json v2 + index.bin)
```

- Product payloads are `<uuid[0:2]>/<uuid>.bin`, keyed by UUID; the `SPRD v3` envelope stores a fixed 64-byte prefix
  with separate header and bulk sizes/checksums, followed by an optionally LZ4-compressed header (type, typed
  dependencies with hard/soft flags, typed metadata) and a raw bulk section.
- `AssetCatalog` (`catalog.bin`, binary `SCAT v1`) is the single authoritative runtime index per target: it stores
  canonical logical path -> UUID mappings, asset types, chunk assignments, dependency edges (with flags), and header/bulk
  byte sizes with an integrity checksum, supporting lock-free binary search on the validated buffer.

## Two-level path resolution

`AssetManager::LoadAssetFromPath` resolves a path to a UUID:

1. **Product catalog** (level 1, shipped): `AssetCatalog::FindPath` across mounted product bundles.
2. **Source catalog** (`ISourceCatalog`, level 2, editor only): `ResolvePath` / `Exists` / `GetType` / `GetTarget` /
   `GetSourcePath`, backed by `AssetDataBase`; runtime builds inject no source catalog.

## Loading, dependency decoupling, and on-demand cook

`AssetManager::LoadAsset(uuid, policy, outError)` and `LoadAssetAsync(uuid, policy)` load **only the requested
single asset**. `SPRD` `header.dependencies` remain pure static reference metadata (for `AssetTool pack` closure
traversal, `AssetTool audit`, `AssetDependencyGraph`, hot-reload `reverseDeps`, and explicit closure loading); a
single-asset load never implicitly loads dependencies or cascades a missing/corrupt child product into parent failure.

1. **Product exists** -> read and validate the 64-byte `SPRD v3` prefix + header via positional `IFile::ReadRange` on
   `ioPool` (coalesced per UUID through `InFlightLoad` slots), then deserialize the requested asset on `loaderPool` and
   bind handle-free lazy bulk access via `BulkIoService` (`ReadBulk` / `ReadBulkAsync` / `ReleaseBulk`). Sibling or
   child references remain plain `Uuid` / `AssetRef<T>` fields for each domain consumer to load lazily or skip (e.g.
   overridden materials, inactive textures, out-of-range streaming cells).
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

Callers that require a full transitive graph before proceeding (such as preloading bundles, editor preview preflight, or
export validation) use `AssetManager::LoadAssetClosure(rootUuid, policy)` / `LoadAssetClosureAsync(rootUuid, policy)`:

- Walks `header.dependencies` depth-first with sibling prefetch, diamond deduplication, and deterministic cycle
  detection (`AssetLoadError::DependencyCycle`, `AssetClosureResult::hasCycle`), honoring the caller's
  `AssetLoadPolicy` at every node.
- Strongly pins every visited asset in `AssetClosureResult::assets` so weak cache entries stay alive for the lifetime
  of the result.
- Reports structured per-node failures (`AssetClosureResult::failures`, `Succeeded()`, `Find()`), allowing callers to
  inspect exact failed UUIDs and reasons while retaining loaded nodes.

## Cook configuration (`cook_targets.jsonc`), `CookEngine`, and `AssetDdc`

Target cook settings are configured via reflected domain structs in `configs/cook_targets.jsonc` (with `extends`
inheritance from engine defaults and per-asset `cook.settings` overrides in `assets.jsonl`):

- **Single unified `CookEngine`**: both editor in-process cooking (`AssetCookService`) and headless CLI batch cooking
  (`AssetTool --cook-all --target <target>`) share one `CookEngine` pipeline with topological wave execution,
  two-phase dependency graph resolution (static source graph + cooked product graph), and orphan product reclamation.
- **Content-addressed `AssetDdc`**: SHA-256 `CookKey` hashes over `sourceUuid`, builder ID/version, target, reflected
  effective settings, source bytes, builder-declared additional inputs (`GatherBuildInputs`), and direct
  dependency cook keys. On cache hit, `AssetDdc` validates header and `bulkChecksum` integrity before materializing
  products into `Intermediate/cooked/<target>/` and atomically committing `catalog.bin`.

## Dependency graph

`AssetDependencyGraph` stores directed asset dependency edges and answers forward/reverse queries directly. Forward
edges come from product headers and `SCAT v1` catalog metadata at runtime, and from `AssetSourceInfo::dependencies` in
the editor; dependencies are not stored in `assets.jsonl`. At runtime, `AssetManager` maintains paired forward and
reverse dependency edge maps updated on load, product publication, and product removal so hot-reload notifications
(`GetReverseDependencies`) never retain stale edges after dependencies change or products are deleted.

## World asset roots and C++ packaging closure

A World lists its explicit shipped asset roots in `assetRoots`:

```json
{"actors": [], "assetRoots": [
  {"uuid": "...", "type": "AuroraMesh"},
  {"uuid": "...", "type": "AuroraSkin"},
  {"uuid": "...", "type": "AuroraSkeleton"},
  {"uuid": "...", "type": "AnimationGraph"}
]}
```

- `AssetTool pack` discovers primary Worlds (skipping auxiliary sublayers, prefabs, and payload layers), resolves
  `ExportPreset.worlds` / `extraRoots` / `chunks`, walks transitive dependencies strictly from `SCAT v1` `catalog.bin`,
  verifies every reachable `SPRD v3` product against its catalog metadata (sizes, checksums, type, and dependency flags),
  and writes either a loose runtime tree or zero-temp-stage `SKYPGK2` volumes + `package.meta`.
- `AssetTool audit --package <dir> --verify-payloads --shipping` mounts the final packaged output via the real runtime
  `CreateBundleFileSystem`, verifies `configs/modules_game.json` (`defaultScene` + zero forbidden dev/builder modules),
  verifies `products/catalog.bin` closure completeness and decodes every product via `*.Metadata` handlers, validates
  `products/shaders/distribution.json` + `index.bin`, and enforces zero compiler/builder/shader-source contamination.

## Generated products and checked publication

The source catalog records generated products with stable source-local keys, UUIDs, types and their owner source.
Recook and source moves preserve matching identities; copies allocate independent identities. Child dependencies
retain the child UUID while cook requests resolve the actual source owner. Requests for children of one source
coalesce per target, and each waiter fails if its requested product was removed or not produced.

Runtime products use only `<uuid[0:2]>/<uuid>.bin` encoded by `ProductCodec` (`SPRD v3`). A fixed 64-byte
little-endian prefix stores magic `0x44525053` (`SPRD`), version `3`, flags (optional LZ4 header compression), codec ID,
UUID, `headerSize`, FNV-1a64 `headerChecksum`, `bulkSize`, and FNV-1a64 `bulkChecksum`. The header section contains the
asset type, typed UUID dependencies with hard/soft flags, and typed metadata; the raw bulk section follows immediately
so runtime header loads validate and read only prefix + header via `IFile::ReadRange` without touching bulk bytes.
`InspectProduct` / `VerifyFullProduct` additionally streams and validates `bulkChecksum`. Loading and inspection reject
invalid version, identity, length, or checksum before accepting content.

`SaveAsset`, `SaveProducts`, and `SaveProductData` return `ProductStatus`. All batch inputs are encoded/validated and
temporary files are staged outside locks and verified via `WriteFileExclusive` + `GetSize()` before atomic per-file
replacement. Failure before replacement leaves destinations untouched. A partial replacement or `catalog.bin` failure
invalidates the affected batch and propagates failure through cook/package; checked cleanup errors remain failures.

A later load after a successful save creates a fresh immutable object with `GetInstanceId()` / `GetRevision()`,
broadcasts `OnAssetReload`, and records the UUID in `AssetManager`'s bounded `ProductChangeFeed`
(`ConsumeProductChanges`) for targeted consumer cache invalidation (e.g. `SceneAssetSource::Refresh()`). Retained
objects keep their active CPU data and already-bound handle-free `BulkSliceRef` tokens backed by `BulkIoService`
(pinned before replacement; on-disk `.bulk_gen` snapshots are only used in writable development workflows and never
written into read-only shipping bundles). Bulk reads do not reopen the UUID path to select a newer file; shared
`Asset<Texture>` instances retain their bulk backings for sibling consumers and device resets while `BulkIoService`'s
LRU FD pool bounds open OS handles, and single-owner CPU assets (such as `AnimationClip` and `AudioClip`) call
`ReleaseBulk()` once decoded. Existing GPU leases/pins still determine submitted resource retirement.
`LoadAsset(..., AssetLoadPolicy::ProductsOnly)` never starts cook; `InspectProduct`
returns checked type, dependencies, formatVersion, header/bulk checksums, and payload without loading dependencies or
mutating the asset cache.

Format changes do not provide dual readers or automatic product migration; clear old cooked directories and recook via
`AssetTool --cook-all`. Stable source UUIDs in `assets.jsonl` and generated child identities remain the authoring
contracts.

## Async execution

`AssetExecutor` owns three `sky::ThreadPool` instances with split atomic task counters (`activeLoadTasks`,
`activeCookTasks`):

- **`ioPool`**: positional header/bulk reads (`SubmitIoTask`) and `LoadAssetClosureAsync` traversal, so disk I/O or
  closure waits never starve deserialization or calling threads.
- **`loaderPool`**: single-asset deserialization (`SubmitLoadTask`).
- **`cookPool`** (lazily started, destroyed first on teardown): in-process editor/offline cooking (`PushCookTask`), so a
  cook never occupies an I/O or loader worker and runtime builds that never cook spawn zero cook threads.

Single-asset completion uses a standalone idempotent `AssetLoadBarrier` (`std::promise<void>` +
`std::shared_future<void>`, decoupled from `ThreadPool::TaskNode`), so load barriers resolve synchronously without an
extra thread-pool hop. `Framework`'s public headers do not expose taskflow.

## Source-asset mutation

`AssetDataBase` provides copy-on-write (COW) framework mutation APIs (wired into `AssetMutationService` in the editor):

- `MoveAsset(from, to)` keeps the UUID, relocates the manifest entry, and removes stale cooked `.bin` / `catalog.bin` entries.
- `DuplicateAsset(from, to)` locks the source directory, copies the file, and assigns a new UUID.
- `RemoveAsset(id)` / `DeleteAsset(id)` removes the manifest entry (and file for `DeleteAsset`) and cleans writable cooked products.

## Runtime product catalog (`SCAT v1`)

At runtime the only lookup table is the binary **`catalog.bin`** (`SCAT v1`); the source tree and `assets.jsonl`
manifests are absent.

- **Register product roots**: `AssetManager::AddAssetProductBundle(new AssetProductBundle(productFs, key))`
  (unifying loose directory roots and read-only `PackageFileSystem` `SKYPGK2` mounts). `AssetCatalog` snapshots are
  loaded once on mount and refreshed cleanly without evicting unrelated cached assets.
- **Product paths**: `<productFs>/<uuid[0:2]>/<uuid>.bin`; each file carries the checked `SPRD v3` prefix/header/bulk envelope.
- **By path**: `LoadAssetFromPath(path)` -> `NormalizeLogicalPath(path)` -> `AssetCatalog::FindPath()` -> `LoadAsset(uuid)`.
- **By UUID**: `LoadAsset(uuid)` validates the `SPRD v3` prefix + header via `ReadRange`, deserializes the typed header
  (with optional LZ4 decompression via `CompressionManager`), and binds handle-free `BulkIoService` bulk access.
- Runtime sets **no source catalog**, so there is no path fallback beyond `catalog.bin`; a miss fails.

## Key types

| Type | Role |
|---|---|
| `AssetDataBase` | Single-authority COW source catalog, `assets.jsonl` manifests, mutation, build entry |
| `ISourceCatalog` | Narrow editor-side query interface used by the loader |
| `AssetIndexFile` / `AssetIndexFileCache` | Generic keyed JSON-Lines index file + parsed cache (backs `assets.jsonl`) |
| `AssetCatalog` | Binary `SCAT v1` runtime product catalog (`catalog.bin`: paths, types, chunks, deps, sizes) |
| `ProductCodec` | Stateless `SPRD v3` 64-byte prefix + split header/bulk encoder and verifier |
| `BulkIoService` | Handle-free bounded async/sync bulk range reader with cancellation & snapshot isolation |
| `AssetRef<T>` | Typed serializable asset reference wrapper around `Uuid` |
| `AssetManager` | Product mounts, `SCAT v1` catalog lookups, single-asset & closure loading, change feed |
| `AssetClosureRequest` / `AssetClosureResult` | Explicit transitive dependency closure loading, strong pins and per-node failure reporting |
| `AssetLoadError` | Structured single-asset and closure load error taxonomy |
| `CookEngine` / `AssetDdc` | Unified wave-parallel cook engine, reflected `cook_targets.jsonc`, and SHA-256 content-addressed DDC |
| `PackageWriter` / `PackageFileSystem` | Unified C++ `SKYPGK2` multi-group/multi-volume read-only container writer & O(1) positional reader |
| `AssetDependencyGraph` | Forward/reverse dependency queries |
| `AssetExecutor` | Three-pool executor (`ioPool`, `loaderPool`, lazily-started `cookPool`) |

## Packaging (`AssetTool pack` & `SKYPGK2`)

A shipped game package contains the target's cooked **products** (`catalog.bin` + `<uuid>.bin` payloads pruned to the
reachable dependency closure), compiled target shaders, and sanitized runtime configs, plus the engine and game modules.
It does **not** contain raw `assets/` source files, and the runtime has no source catalog. Running with `--project <dir>`
is a development-only convenience and is rejected in Shipping builds (`SKY_DEVELOP=OFF`).

`python/package_project.py` (with `python/package_gates.py` and `python/apple_distribution.py`) orchestrates native
platform builds and delegates asset cooking, shader usage emission, closure pruning, chunk grouping, `SKYPGK2` container
packing, and deep payload verification directly to the unified C++ `AssetTool` CLI (`--cook-all` chained with
`--emit-shader-usage`, `pack`, and `audit --package --verify-payloads --shipping`):

- **Packed runtime (`assetPackaging: "pkg"`)**: packs configs, base/DLC chunk products, and compiled shaders directly
  into multi-group `SKYPGK2` volumes (`baseNNN.pkg`, optional `<chunk>NNN.pkg`, `shadersNNN.pkg`) indexed by a single
  **`package.meta`** manifest at the bundle root (Android `assets/`, HarmonyOS `resources/rawfile/`, iOS `.app/`,
  macOS `.app/Contents/Resources/`, Windows/Linux next to the launcher) with zero intermediate staging copies.
- `Platform::GetBundleFileSystem()` opens `package.meta` into one read-only `PackageFileSystem` supporting concurrent
  positional `ReadRange`, while `Platform::GetUserDataFileSystem()` provides an isolated writable directory for saves
  and runtime data.
- On Android and HarmonyOS, Gradle/Hvigor disable archive compression for `.pkg` and `.meta` (`ZIP_STORED`) so direct
  random access works without extraction.
- LDR GPU block compression is decoupled from `Aurora.Cook` behind `IImageBlockEncoder` and the cross-DLL
  `ImageBlockEncoderRegistry` (`AuroraImageBuilder::GetVersion()` folds active encoder identities and versions into
  `AssetDdc` keys). Optional desktop developer builder plugins provide codecs on Windows, Linux, and macOS (x86_64 and
  arm64): `plugins/texcomp/bc` (`TexComp.BC`, `-DSKY_BUILD_TEXCOMP_BC=ON`, pure-C++ `bc7enc_rdo`, default `OFF`) and
  `plugins/texcomp/astc` (`TexComp.ASTC`, `-DSKY_BUILD_TEXCOMP_ASTC=ON`, `astc-encoder`, default `OFF`). When no
  matching encoder plugin is enabled/loaded, compressed RGBA8 2D texture cooks fail closed with a diagnostic pointing to
  the required plugin switch or `encode=NONE`, while HDR/non-RGBA8 textures continue cooking uncompressed.

## Cook execution modes

- **Editor in-process cook**: `AssetCookService` dispatches `RequestCook` / `RequestCookAll` preparation and execution
  onto `AssetExecutor`'s dedicated `cookPool` off the UI thread, publishing completion on `ThreadRole::Main` via
  `EditorAssetCatalog` callbacks and updating `AssetManager`'s product change feed.
- **Headless CLI (`AssetTool`)**: `tools/asset_tool` runs as a stateless wave-parallel batch CLI supporting
  `--cook-all`, `--cook-ids`, `--target` / `--platform`, `--emit-shader-usage`, `pack`, `audit --package`,
  `--export-scene`, and `--dump-catalog`.

## Limitations

- Engine assets without a committed `assets.jsonl` entry fall back to path-derived identity during mount scans.
- Texture block compression plugins (`SKY_BUILD_TEXCOMP_BC` and `SKY_BUILD_TEXCOMP_ASTC`) default to `OFF` and are
  desktop developer (`SKY_DEVELOP=ON`) builder-only modules; enable the desired plugin switch when cooking compressed
  `BC7`/`ASTC` targets or override `image.encode` to `NONE` for uncompressed cooking.
