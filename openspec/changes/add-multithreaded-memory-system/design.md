## Context

SkyEngine runs heavily multithreaded workloads across `TaskExecutor` (ECS, ParticleKernels, Terrain, Navigation, Network Replication), `AssetExecutor` (`ioPool`, `loaderPool`, lazy `cookPool`), `Aurora` per-`DeviceFrameContext` `FrameEncodeWorker` pools, `Jolt` physics worker threads, and `ThreadDispatcher` (`Main`, `Render`, `Device`). Across Windows, Linux, macOS, iOS, Android, and HarmonyOS, SkyEngine supports both dynamic module packaging (`Core` is `STATIC` linked into every `SHARED` plugin/module DLL loaded via `LoadLibrary` or `dlopen(..., RTLD_LOCAL)`) and monolithic static packaging (`SKY_MODULE_STATIC`, e.g., iOS).

Current audit findings in `engine/core` and subsystems:
- `SystemAllocator` (`engine/core/src/memory/Allocator.cpp`) has its `impl` commented out (`nullptr` dereference on call); modules fall back to heterogeneous OS CRT heaps.
- `FrameAllocator` executes 5 `seq_cst` atomics on every single-threaded bump allocation; `LinearStorage` asserts on oversize allocations, aligns relative offsets instead of real pointers (breaking over-alignment), and erases excess blocks on `Rewind()` causing mid-frame churn; `TransientAllocator` throws `std::bad_alloc()` and constructs a dummy `storage(1)` when wrapping external storage.
- `SmallVector::EnsureCapacity` leaks previous heap buffers when growing from heap to heap and ignores `align_val_t`.
- `SpinLock` yields immediately on contention without TTAS / CPU pause backoff; `ThreadPool::AllocNode` / `ReleaseNode` serialize all workers on one `nodePoolLock`.
- `engine/core/include/core/std/Container.h` defines `std::pmr` aliases that have zero callers across the repository.
- `JoltWorld` uses `JPH::TempAllocatorMalloc` and `JPH::RegisterDefaultAllocator()`; CPU memory is not attributed per module/subsystem, not reported to `BudgetRegistry::CPU_RAM`, and does not trim on `BudgetPressureState` or OS low-memory signals.

## Goals / Non-Goals

**Goals:**
- Achieve zero-lock, zero-atomic hot-path allocations (`1.5–4 ns` for scratch/frame arenas, `3–7 ns` for small heap/pool fast paths) under 16+ concurrent threads.
- Keep baseline RAM and virtual address overhead strictly bounded across 20+ worker threads (`<= 93 KiB` max TLS cache per thread, zero 32 MiB per-thread VA segments, zero per-object headers in Shipping).
- Guarantee 100% cross-DLL allocation/deallocation safety (including C++ static initialization prior to `Environment::Attach`) across Windows, Linux, macOS, Android, HarmonyOS, and iOS.
- Support global `operator new`/`delete` interception with automatic, accurate per-module live-byte attribution (including cross-module ownership transfers) plus optional `SKY_MEM_TAG_SCOPE` subdivision.
- Enforce SkyEngine's no-throw contract (`noexcept` engine APIs, deterministic OOM trim-and-retry, no `throw std::bad_alloc()`).
- Unify CPU memory accounting with `BudgetRegistry::CPU_RAM`, `BudgetPressureState` / OS low-memory trim, Tracy (`SKY_USE_TRACY`), ASan region poisoning, and `--mem-stomp` page-guard diagnostics.
- Plan all 4 stages cohesively in one change while keeping implementation cleanly partitioned into 4 independently buildable and verifiable stages.

**Non-Goals:**
- Replacing GPU device memory allocators (VMA, DX12/Metal heaps, `Aurora` `FrameTransientPool`); GPU VRAM remains owned by Aurora RHI while both CPU RAM and GPU VRAM unify under `BudgetRegistry`.
- Introducing external third-party general-purpose heap dependencies (`mimalloc` / `jemalloc` / `tcmalloc`).
- Rewriting standard containers globally (`std::vector`/`std::string`/`std::unordered_map` remain first-class via global `operator new` override; only hot transient/inline paths use arena containers and `SmallVector`).
- Adding an Editor Memory Profiler UI panel in this change (console `mem.dump` / `mem.trim` and `BudgetRegistry` snapshots provide the data substrate; editor UI follows once telemetry lands).

## Decisions

### Decision 1: Conditional `SHARED`/`STATIC` Process Anchor `SkyMemory` (C-ABI)
- **Choice**: Create a minimal, zero-business-dependency target `SkyMemory` under `engine/core` (linked publicly by `Core`). Under dynamic module packaging it builds as `SHARED` (`SkyMemory.dll` / `libSkyMemory.so` / `libSkyMemory.dylib`); under `SKY_MODULE_STATIC` (including iOS) it builds as `STATIC`.
- **Rationale**: In dynamic mode, `Core` is `STATIC` and linked into every plugin DLL loaded with `RTLD_LOCAL` / Windows separate IAT / macOS two-level namespace. A static heap inside `Core` splits into one heap per DLL (crashing cross-DLL `delete`), cannot be rescued by `Environment::Attach` (DLL static constructors run before `LoadLibrary`/`dlopen` returns), multiplies `ChunkPool`/`PageMap`/TLS memory by module count, and breaks global budget trimming. A single OS-loaded `SkyMemory` shared anchor guarantees exactly one process heap initialized before any module static constructor.
- **Alternatives considered**:
  - *Pure static `Core` + `Environment` dispatch*: Fails during DLL static initialization, forbids global `operator new` override, and adds indirection overhead.
  - *Making all of `Core` a `SHARED` DLL*: Requires massive `SKY_CORE_API` export annotations across hundreds of headers and violates SkyEngine's minimal-churn rule.

### Decision 2: Custom Lightweight `SkySlabHeap` over `mimalloc` / `rpmalloc`
- **Choice**: Implement a self-contained ~2k LoC `SkySlabHeap` inside `SkyMemory` with three size tiers, a 3-level lock-free `PageMap`, and a sharded 64 KiB/256 KiB `ChunkPool`:
  - **Small (`1..2048 B`, 26 compact classes, avg ~7% internal fragmentation)**: Served from **16 KiB Spans** (4 spans packed into one 64 KiB `ChunkPool` block). Each thread holds a bounded intrusive TLS batch cache capped at **~92.6 KiB max per thread** (32 items for 8–64B, 16 for 80–256B, 8 for 320–1024B, 4 for 1280–2048B). Cross-thread `Free()` pushes onto the freeing thread's TLS cache with zero atomics and batch-flushes half-batches to a per-size-class `CentralBin` (transfer cache + owning-span return; spans with `inUseCount == 0` return immediately to the 64 KiB chunk/OS).
  - **Medium (`2049..32768 B`, 13 classes)**: Served from **64 KiB Spans** via per-class `CentralSpanBin` (no TLS hoarding).
  - **Large (`> 32768 B` or `alignment > 32768`)**: Served directly via L0 `VirtualMemory` (optional small bounded reuse cache purged under pressure).
  - **Over-alignment invariant**: Requests with `alignment > TrailingZeroAlignment(slotSize)` promote to the smallest size class satisfying `slotSize >= size && (slotSize & (alignment - 1)) == 0` (or `Large` if `> 32 KiB`); Span `dataBase` is aligned to `min(slotSize_pow2, 4096)` (>= 64B).
  - **3-Level Lock-Free `PageMap`**: Indexes 64 KiB chunks (`addr >> 16`) via `11 + 11 + 10` bits (48-bit VA; expandable top slot for 57-bit LA57). Costs ~160 KiB RAM per 1 GiB heap. Leaf encoding: `0` = invalid/foreign; `bits[1:0]=1` = SmallChunk (`span = ptr & ~0x3FFF`); `2` = MediumSpan (`span = ptr & ~0xFFFF`); `3` = `LargeAllocDesc*` in upper 62 bits. Lookup is 3 lock-free array loads (~2 ns), immune to arbitrary user over-alignment.
- **Rationale**: `mimalloc` v2 reserves 32 MiB segments per thread (hurting iOS VA limits across 20+ worker threads), retains 64 KiB per-thread pages per active size class (24–40 MiB baseline RSS across SkyEngine's multiple thread pools), and lacks a per-slot `moduleId` field (forcing either 16B/object wrapper bloat or per-thread×module heap explosion). `SkySlabHeap` caps 24-thread worst-case TLS RSS under 2.2 MiB (typical < 500 KiB), has zero third-party build maintenance, and natively supports 2-byte/slot module+tag sidecar accounting in Profile/Develop (0 bytes in Shipping).
- **Alternatives considered**:
  - *`mimalloc` v2/v3*: Stronger general-purpose tuning, but high per-thread VA/RSS tax across multiple thread pools and poor fit for zero-header per-module tracking.
  - *`rpmalloc`*: Requires explicit thread init/finalize on arbitrary OS threads and lacks native per-slot module sidecars.

### Decision 3: Unique Generated Per-Module `operator new/delete` Stubs + 2B/Slot Sidecar
- **Choice**:
  - Under `SKY_OVERRIDE_GLOBAL_NEW=ON` (auto-disabled under ASan), `sky_add_exe` / `sky_add_library(SHARED)` / `sky_add_test` generates a target-unique C++ file `${CMAKE_CURRENT_BINARY_DIR}/generated/sky_mem_stub_<TARGET>.cpp` (strictly satisfying `CMakeSourceOwnership` with zero bypasses).
  - Each stub defines hidden-visibility (`__attribute__((visibility("hidden")))` on ELF/Mach-O; private linkage in DLL on Win32) global `operator new` / `operator delete` (normal, array, `align_val_t`, `nothrow`, sized delete) that registers `SKY_MEMORY_MODULE_NAME` once with `SkyMemory` (`uint8_t moduleId`, max 256 modules) and forwards to `SkyMem_Alloc` / `SkyMem_Free`.
  - In `SKY_MODULE_STATIC` builds, only the final executable receives the stub; per-subsystem attribution relies on `SKY_MEM_TAG_SCOPE(MemoryTag::...)` pushed onto a 16-deep TLS tag stack.
  - In Profile/Develop builds (`SKY_MEMORY_TRACKING=1`), each `SpanHeader` embeds a compact `uint16_t slotMeta[capacity]` array (`moduleId:8 | tagId:8`, ~1.5–3% overhead; `LargeAllocDesc` stores the same `uint16_t`). `slotIdx` is computed via fixed-point reciprocal multiplication (no hardware division). On `SkyMem_Free(ptr)`, the original `moduleId` and `tagId` are recovered so cross-module frees accurately debit the allocating module. In Shipping builds, `slotMeta` compiles out to 0 bytes.
- **Rationale**: Gives zero-boilerplate, leak-accurate per-module memory breakdowns for all STL and third-party allocations inside every DLL without corrupting alignment or adding 16B headers.

### Decision 4: Retire `std::pmr` Aliases (`engine/core/include/core/std/Container.h`)
- **Choice**: Remove `PmrResource`, `PmrVector`, `PmrList`, `PmrHashMap`, `PmrString`, `PmrUnSyncPoolRes`, `PmrSyncPoolRes`, and `PmrMonoBufferRes` (confirmed 0 active usages in the repository) and update the `build` spec requirement while preserving the no-Boost guarantee.
- **Rationale**: `std::pmr` imposes virtual dispatch per allocation, adds a pointer to every container, conflicts with SkyEngine's no-throw contract, and carries libc++/platform availability quirks. Standard containers (`std::vector`, etc.) now route automatically to `SkySlabHeap` with module tracking, while hot transient paths use non-virtual `ScratchVector`/`FrameVector`/`TransientVector` and fixed `SmallVector`.

### Decision 5: Four-Tier L2 Multithreaded Allocators + `ThreadMemoryContext`
- **`ThreadScratchArena` (Double-Bank Ping-Pong)**: Each thread owns 2 bump banks in `ThreadMemoryContext`. `AcquireScratch(conflict)` picks the non-conflicting bank and returns RAII `ScratchScope`, allowing functions to build output in a caller's arena while safely using local scratch without aliasing. Aligns real pointer addresses (`uintptr_t`), handles oversize blocks on a separate linked list without displacing the active chunk, keeps 1 `spareChunk` to avoid `Rewind()` churn, and uses plain non-atomic thread-local counters.
- **`RingFrameAllocator` (N-Buffered Pipelined Frame Arena)**: Supports `kFrameSlots = 3` (configurable 2–4) concurrent in-flight frame epochs. Every thread maintains `frameCursors[kFrameSlots]` for 0-lock parallel writes; chunk acquisition links chunks onto `slot.chunkList` with 1 CAS per 64 KiB. `EndFrame(epoch)` bumps `slot.generation` (lazily invalidating all threads' stale cursors without stopping workers) and batch-returns all chunks to `ChunkPool`.
- **`ConcurrentObjectPool<T>` (ABA-Free Owner-Slab MPSC)**: Allocates 64 KiB aligned slabs from `ChunkPool` (`SlabHeader* = ptr & ~0xFFFF`), uses intrusive freelists inside freed slots (over-alignment safe), zero-atomic same-thread `localFree`, lock-free MPSC CAS push to `slab->remoteFree` on cross-thread free, and single-owner bulk harvest via `remoteFree.exchange(nullptr, acq_rel)` (eliminating ABA without 128-bit CAS). Thread exit moves non-empty slabs to `orphanList` for adoption; empty slabs return to `ChunkPool`.
- **`VirtualLinearArena` / `AtomicVirtualLinearArena` & `TLSFSubAllocator`**: Reserve-once, commit-on-demand pointer-stable arena (platform-capped reserve size: 16–32 MiB mobile, 256 MiB–1 GiB desktop) for `NameAllocator` / tables; parameterized offset-only `TLSFSubAllocator` for fixed-cap/GPU sub-allocation.
- **Thread Lifecycle**: `ThreadPool::WorkerLoop` explicitly warms and flushes `ThreadMemoryContext`; ad-hoc OS/plugin threads clean up safely via `SkyMemory` `DllMain(DLL_THREAD_DETACH)` on Win32 and `pthread_key_create` destructor on POSIX.

### Decision 6: Zero-Contention Stats, `BudgetRegistry`, Pressure Trim & Diagnostics
- **Per-Thread Delta Shards**: Each thread updates its cache-line-aligned `ThreadStatShard` (`int64_t liveBytesDelta`, `allocCount`, `freeCount` per module and tag) with no global atomics. `MemoryManager::TickFrame()` folds active and retired shards once per frame into exact module/tag totals, reports to `BudgetRegistry::CPU_RAM`, emits `TracyPlot` / `TracyAllocN` / `TracyFreeN` (when `SKY_USE_TRACY=ON`), and checks `BudgetRegistry::GetPressureState().ramPressure` (plus OS low-memory hooks) to execute graduated trim (`ELEVATED` → slow `ChunkPool` decommit; `HIGH` → collect empty spans/slabs; `CRITICAL` → full purge + `IMemoryReclaimListener` broadcast).
- **ASan & `--mem-stomp`**: Under `__SANITIZE_ADDRESS__`, global `operator new` override is disabled so ASan owns general heap checks while custom L2 arenas/pools poison/unpoison regions via `__asan_poison_memory_region`. Opt-in `--mem-stomp` places allocations right-aligned against a `PAGE_NOACCESS`/`PROT_NONE` guard page and decommits immediately on free.
- **No-Throw OOM**: Explicit APIs return `nullptr`; non-`nothrow` `operator new` invokes `OomReclaimHandler` (1 emergency trim + retry) and aborts deterministically with diagnostics on unrecoverable OOM rather than throwing.

## Risks / Trade-offs

- **[Risk] Windows `DllMain(DLL_THREAD_DETACH)` loader-lock restrictions during TLS cleanup** → **Mitigation**: Inside `DLL_THREAD_DETACH`, never call `LoadLibrary`, never acquire heavy OS locks, and never call `VirtualFree` if avoidable; detach only moves the thread's `TlsSmallCache` / `ThreadStatShard` / orphan slabs onto lock-free/TTAS-protected transfer lists inside `SkyMemory` so actual page decommit happens safely outside loader lock on the next allocation or `TickFrame()`.
- **[Risk] Re-entrant allocations inside `MemoryTracker` / `Tracy` / `Logger` hooks** → **Mitigation**: Guard every tracking/logging/OOM callback with a per-thread `inTrackerHook` depth counter in `ThreadMemoryContext` and pre-allocate `ThreadStatShard` / `PageMap` nodes directly from `VirtualMemory` rather than `operator new`.
- **[Risk] Static initialization / destruction order across EXE and resident DLLs (allocating before `SkyMemory` init or freeing after teardown)** → **Mitigation**: `SkyMemory` uses lazy zero-init / `InitOnce` on first C-ABI call (no non-trivial static constructors required) and intentionally keeps the root heap descriptor resident until OS process exit (matching SkyEngine's resident-module contract; leak dump runs at controlled `Application::Shutdown` / `atexit` hook without tearing down backing pages still referenced by late CRT destructors).
- **[Risk] Third-party libraries (e.g., CRT/Qt/system libraries) returning CRT-allocated pointers that engine code frees, or vice versa** → **Mitigation**: Never mix `malloc`/`free` with `operator new`/`delete`; keep `AlignMalloc`/`AlignFree` paired on `SkyMemory`; audit `std::malloc` callers (clipboard helpers in `Platform` already pair with `FreeClipBoardText`); `PageMap` `0`-entry check catches any accidental foreign-pointer `Free` immediately in Debug/Develop.
- **[Risk] Apple Silicon / iOS / Android 15+ 16 KiB system page size & iOS VA reserve caps** → **Mitigation**: Query `VirtualMemory::QuerySystemInfo()` dynamically, align commit units to `max(pageSize, 64 KiB)`, and scale default `VirtualLinearArena` reserve limits by `SKY_MOBILE`.
- **[Risk] `SkySlabHeap` edge-case bugs in early rollout** → **Mitigation**: Keep `SKY_OVERRIDE_GLOBAL_NEW` toggleable in CMake, include an isolated 16-thread fuzz/stress/ABA/cross-DLL probe suite in `CoreTest` before enabling globally in Stage 2, and keep ASan mode cleanly separated for continuous verification.

## Migration Plan

All 4 stages are planned under this single change and implemented sequentially so each stage compiles cleanly, passes headless CI (`CoreTest` + `CMakeSourceOwnership`), and can be reviewed/merged atomically:
1. **Stage 1 (Core Fixes, PMR Retirement & L0 `VirtualMemory`)**: Fix `SmallVector`, `SpinLock`, `LinearStorage`, `FrameAllocator`, `TransientAllocator`; remove unused `Container.h` PMR aliases; implement cross-platform `VirtualMemory` + unit tests.
2. **Stage 2 (`SkyMemory` Anchor, `SkySlabHeap`, Module Stubs & Telemetry)**: Add `SkyMemory` target (`SHARED`/`STATIC`), `ChunkPool`, 3-level `PageMap`, `SkySlabHeap`, CMake unique generated per-target `operator new` stubs, `MemoryTracker` + `BudgetRegistry::CPU_RAM` + Tracy + pressure trim, and cross-DLL + 16-thread stress tests.
3. **Stage 3 (L2 Multithreaded Allocators)**: Implement `ThreadMemoryContext`, double-bank `ThreadScratchArena` + arena containers, `RingFrameAllocator`, `ConcurrentObjectPool<T>`, `VirtualLinearArena`, hardened `TLSFSubAllocator`, ASan poisoning, and contention micro-benchmarks.
4. **Stage 4 (Hot-Path Adoption & Diagnostics)**: Migrate `ThreadPool::TaskNode`, `NameAllocator`/`NameDataBase`, `Jolt` (`JoltBackend`/`JoltWorld`), `Recast`, `Aurora` Vulkan `VkAllocationCallbacks` & RDG/Encode scratch, `ParticleKernels`, `Network::ReplicationHost`; add `--mem-stomp`, `mem.dump`, and `mem.trim`.

Rollback at any stage: Stage 2 global `operator new` override can be toggled off via `-DSKY_OVERRIDE_GLOBAL_NEW=OFF` without reverting L0/L2 allocators or Stage 1 fixes.
