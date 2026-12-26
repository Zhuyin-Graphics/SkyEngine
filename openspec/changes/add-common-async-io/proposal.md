> Status (2026-12-26): **reconciled onto Asset System V3** (rebased after archived `2026-12-23-refactor-asset-vfs-identity-and-metadata-roles`, `2026-12-23-redesign-asset-dependency-graph-and-sprd-v3`, `2026-12-23-redesign-unified-cook-engine-and-ddc`, `2026-12-23-redesign-runtime-bulk-io-and-hot-reload`, and `2026-12-23-redesign-cpp-packager-and-platform-parity`). Foundational V3 layers are already shipped: concurrent positional `IFile::GetSize`/`ReadRange` across Native/Android/HarmonyOS/`PackageFile`, `SPRD v3` Header/Bulk-split products (`ValidateProductBulk`), `SCAT v1` `catalog.bin`, handle-free `BulkIoService` (bounded LRU FD pool, `.bulk_gen/` immutable snapshots, priority & cancellable `ReadBulkAsync`), three-pool `AssetExecutor` (`ioPool`/`loaderPool`/`cookPool`), non-blocking `LoadAssetClosureAsync`, and domain Bulk-split assets (`NaviMesh` v3, `Terrain` v2, `Vegetation` v2, `PVS` v1, `AudioClip` v1, `Aurora` Mesh/Image/Animation).
> This change now focuses strictly on the **remaining Phase-2 streaming tier** layered cleanly atop Asset V3: **Core WDRR bounded IO scheduler**, **sub-Bulk independently compressed physical blocks & required-closure byte escrow**, and **consumer transactional candidate publication / shader byte routing**.

## Why

Asset System V3 eliminated eager full-file bulk loads, per-asset OS file descriptors, and blocking `ioPool`/`loaderPool` closure waits via `SPRD v3` Bulk separation, `BulkIoService`, and `LoadAssetClosureAsync`. However, under heavy mixed streaming (open-world navigation tiles, large textures/meshes, and shader artifacts competing simultaneously), `BulkIoService` currently dispatches FIFO/priority reads without cross-consumer WDRR bandwidth fairness, hard memory-escrow deadlock prevention across multi-root closures, sub-Bulk block compression for multi-MiB slices, or transactional whole-coordinate Detour candidate swaps.

Status: reconciled design on 2026-12-24; production implementation has not started. Historical research and operation contracts are retained in [industry-references.md](industry-references.md), [io-contract.md](io-contract.md), [product-format.md](product-format.md), and [review.md](review.md) (read with the V3 reconciliation baseline above).

## What Changes

- **Core WDRR Bounded IO Scheduler (`engine/core`)**: Introduce a bounded `IoScheduler` (weighted deficit round-robin, priority/deadline donation, aging, transfer quanta, finite control/handle expansion credits, and exact-range shared-read coalescing) over existing `IFile::ReadRange` / `Completion` / `ContinuationExecutor` primitives, serving as the scheduling engine beneath `BulkIoService` and `ShaderCacheService`.
- **Sub-Bulk Physical Block Extension & Required-Closure Byte Escrow (`engine/framework`)**: Extend `SPRD v3` Bulk payloads with an opt-in independently compressed & CRC32C-checked physical block table (`BlobRef` slices spanning multiple <=1 MiB decoded blocks) while preserving `SCAT v1` `catalog.bin`, `BulkIoService` `.bulk_gen/` / `SKYPGK2` backings, and `LoadAssetClosureAsync` semantics; add conservative closure memory escrow so multi-root preparations never deadlock under hard memory caps.
- **Transactional Consumer Preparation & Shader Byte Routing (`plugins/recast`, `engine/aurora`)**: Add `PreparedBacking` / `PublicationTicket` separation, whole-coordinate transactional Recast candidate builds with query-gate post-lock rechecks and off-tick old-state retirement, and route `ShaderCacheService` index/blob reads and `SceneAssetSource` heavy decode work through the shared Core WDRR scheduler without replacing Aurora's existing GPU uploader or fence retirement.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `core`: bounded WDRR `IoScheduler`, exact-range shared-read coalescing, priority donation, finite control/expansion credits, and explicit root-close/drain semantics over `IFile::ReadRange` and `Completion`.
- `assets`: required-closure byte escrow, `PreparedBacking`/`PublicationTicket` separation, and opt-in sub-Bulk physical block compression/verification layered atop `SPRD v3`, `SCAT v1`, `BulkIoService`, and `AssetExecutor` (`ioPool`/`loaderPool`/`cookPool`).

## Impact

Core file/async (`engine/core`), Framework `BulkIoService`/`AssetManager`/`AssetExecutor`/`ProductCodec` (`engine/framework`), Recast streaming publication (`plugins/recast`), and Aurora `ShaderCacheService`/`SceneAssetSource` (`engine/aurora`). No new module targets, no replacement of `SCAT v1` or `SKYPGK2`, and no second GPU uploader. Concurrent lock-free Detour queries and GPU partial mip/LOD residency remain separate future changes.
