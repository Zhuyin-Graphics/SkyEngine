# Common asynchronous IO implementation tasks (Reconciled onto Asset System V3)

> Status (2026-12-26): **reconciled onto Asset System V3** (archived `2026-12-23-refactor-asset-vfs-identity-and-metadata-roles` through `2026-12-23-redesign-cpp-packager-and-platform-parity`).
> Already shipped by Asset V3 and removed from this change's TODOs: concurrent positional `IFile::GetSize`/`ReadRange` (Native/Android/HarmonyOS/`PackageFile`), `SPRD v3` Header/Bulk split & `ValidateProductBulk`, `SCAT v1` `catalog.bin`, handle-free `BulkIoService` (LRU FD pool + `.bulk_gen/` immutable snapshots + priority & cancellable `ReadBulkAsync`), three-pool `AssetExecutor` (`ioPool`/`loaderPool`/`cookPool`), non-blocking `LoadAssetClosureAsync`, and domain Bulk-split codecs (`NaviMesh` v3, `Terrain` v2, `Vegetation` v2, `PVS` v1, `AudioClip` v1, `Aurora` Mesh/Image/Animation).
> Remaining tasks below track strictly the **Core WDRR bounded IO scheduler**, **sub-Bulk physical block streaming & required-closure escrow**, and **consumer transactional candidate publication / shader routing**.

## 1. Baseline Codec Hardening (Done / Remaining)

- [x] 1.1 Navigation tile/raw length & slice bounds validation (delivered in `NaviMesh` v3 + `ValidateProductBulk`).
- [x] 1.2 Navigation frozen async filters, in-flight cancel accounting, and backoff fairness (delivered in `navigation` spec).
- [ ] 1.3 Audit image slice count and encoded table size bounds before allocation; add outer-valid malformed image product fixtures where missing.

## 2. Core WDRR Bounded IO Scheduler (Layered Under `BulkIoService` & `ShaderCacheService`)

- [ ] 2.1 Expose explicit backend capability flags on `IFile`/sources (immutable-version vs mutable content, alignment, max transfer, concurrency, cancellation) over existing `IFile::ReadRange` / `GetSize`.
- [ ] 2.2 Implement `Singleton<IoScheduler>` lifecycle (`Init`/`Close`/session epochs) inside `Core` without asset or RHI dependencies.
- [ ] 2.3 Implement the IO control loop, per-backend active slots, and blocking-worker backend with bounded consumer WDRR fairness, priority/deadline donation, aging, and non-spinning `TrySubmit` admission (`Accepted`/`Busy`/`Closed`/`Invalid`/`Unsupported`/`CapacityExceeded`).
- [ ] 2.4 Add immutable byte-lease result buffers and exact-range shared-read coalescing with serialized last-cancel vs new-join gate closure (no resurrection after `ClosedToJoin`).
- [ ] 2.5 Reserve control/completion/handle expansion credits ahead of dispatch using Core `Completion`/`ContinuationExecutor` so saturation never starves cancellation, close, or drain; distinguish `WorkDrained`, notifications drained, and retained buffers.
- [ ] 2.6 Route `BulkIoService::ReadAsync` through `IoScheduler` (preserving `.bulk_gen/` immutable snapshots, `SKYPGK2` container backings, and `BulkReadToken` cancellation).
- [ ] 2.7 Test real cancellation/subscription races, segmented reads stopping after orphaning, retained views surviving `Close`/restart, and stalled backends without unsafe retirement.

## 3. Framework Closure Escrow, `PreparedBacking` & Sub-Bulk Physical Blocks

- [ ] 3.1 Extend `SPRD v3` Bulk payload (opt-in flag or `SPRD v4` block table) with independently compressed LZ4 + CRC32C physical blocks (default ~256 KiB target, <=1 MiB decoded) so multi-MiB logical `BulkSliceRef` spans can stream per-block without eager full-slice reads; verify deep audit checks every block.
- [ ] 3.2 Add conservative required-closure byte escrow atop `LoadAssetClosureAsync` / `AssetDependencyGraph` before bulk preparation starts so competing multi-root closures never deadlock under hard memory caps (`CapacityExceeded` when minimum working set exceeds hard limit).
- [ ] 3.3 Add bounded `loaderPool` `TryDispatch`/ready activation for dependency completion without full-queue spinning or worker blocking.
- [ ] 3.4 Separate device-independent immutable `PreparedBacking` (keyed by full snapshot/recipe/dependency closure) from per-consumer `PublicationTicket` (carrying owner session, `deviceEpoch`, dependency identities, and request serial).
- [ ] 3.5 Extend `Application`/`AssetTool` shutdown drain to close `IoScheduler` root admission and drain accepted internal scopes, `loaderPool` preparations, and main-thread continuations before module teardown.

## 4. Navigation Transactional Candidate Streaming

- [ ] 4.1 Layer world-owned desired-set hysteresis, session/request-serial checks, and single full-native-candidate preparation onto existing `NaviMesh` v3 Bulk streaming, reserving active + candidate + retired + scratch memory with explicit `CapacityExceeded` rejection.
- [ ] 4.2 Implement checked whole-coordinate `TryPublish` with base-revision checks, backend query-pending gates with post-lock recheck, transactional rollback preserving prior resident coordinates, and off-tick retirement of replaced native state.
- [ ] 4.3 Test real Recast under delayed/failed/out-of-order reads, direct and async queries, continuous focus changes, detach/reload, and candidate capacity exhaustion.

## 5. Aurora Scene Assets, Materials & Shader Cache Routing

- [ ] 5.1 Route `SceneAssetSource` image/mesh heavy CPU conversion through `PreparedBacking` + `PublicationTicket` validation (`session`, `deviceEpoch`, dependency identities, request serial) while keeping `ResourceUploader` budgets, GPU fences, and retirement authoritative.
- [ ] 5.2 Route `ShaderCacheService` `PRODUCTS` index/blob reads through Core `IoScheduler` (caching immutable index snapshots and coalescing blob reads by `ArtifactID`) and move allowed development shader compilation to bounded `cookPool`/`loaderPool` work without producer-thread `ReadBin`.
- [ ] 5.3 Test hot-reload, material override, world detach, and renderer device restart racing in-flight scene/material/shader preparations.

## 6. Verification & Performance Benchmarks

- [ ] 6.1 Build affected `Core`/`Framework`/`Recast`/`Aurora` targets and rerun `CMakeSourceOwnership` + headless CTest.
- [ ] 6.2 Run deterministic saturation, WDRR fairness, priority donation, shared-cancel, stale-session, and >2 GiB offset range tests against a controllable mock IO backend.
- [ ] 6.3 Benchmark mixed navigation + texture/mesh + shader streaming: record producer submission latency, frame percentiles, actual bytes read, and peak memory vs baseline `BulkIoService`.
