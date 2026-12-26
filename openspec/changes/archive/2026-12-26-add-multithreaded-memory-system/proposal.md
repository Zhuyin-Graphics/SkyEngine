## Why

SkyEngine is heavily multithreaded across `TaskExecutor`, `AssetExecutor` (3 pools), `Aurora` parallel command-encoding workers, `Jolt` physics workers, and dedicated loop threads, yet its CPU memory layer is broken and fragmented: `SystemAllocator` holds a null implementation, `Core` is a static library linked into every runtime DLL (making naive static allocator overrides crash across DLL boundaries), `FrameAllocator` burns 5 `seq_cst` atomics per single-threaded bump while `LinearStorage` has alignment/oversize/rewind-churn defects, `ThreadPool::AllocNode` contends on a single `SpinLock`, `SmallVector::EnsureCapacity` leaks previous heap buffers on growth, and CPU allocations are neither attributed per module/subsystem nor wired into `BudgetRegistry` (`cpu.ram`) or pressure-driven reclamation. We need a unified, lightweight, zero-exception, heavily multithreaded memory management architecture planned end-to-end and implemented in clean, independently verifiable stages.

## What Changes

- **Stage 1 — Core Defect Fixes, L0 Virtual Memory & PMR Retirement**:
  - Fix existing Core memory/concurrency defects: `SmallVector` heap growth leak and over-alignment (`align_val_t`), `SpinLock` TTAS + CPU pause backoff, `LinearStorage` pointer alignment / oversize block handling / non-churning `Rewind`, `FrameAllocator` removal of per-alloc `seq_cst` atomics, and `TransientAllocator` removal of `throw std::bad_alloc()` and redundant dummy `storage(1)`.
  - **BREAKING**: Retire the unused `std::pmr` container/resource aliases in `engine/core/include/core/std/Container.h` (`PmrVector`, `PmrList`, `PmrHashMap`, `PmrString`, `PmrResource`, etc., zero active callers in the repo) while keeping Boost excluded from `Core`.
  - Add platform L0 `VirtualMemory` (`Reserve` / `Commit` / `Decommit` / `Release` / `Protect` / `QuerySystemInfo`) under `engine/core/platform/{windows,unix,macos}` with dynamic page-size handling (4 KiB and 16 KiB Apple Silicon / iOS / Android 15+ devices).
- **Stage 2 — Process-Wide `SkyMemory` Anchor, Custom `SkySlabHeap`, Global `operator new/delete` Override & Module-Level Tracking**:
  - Introduce the minimal zero-business-dependency `SkyMemory` anchor target (`SHARED` under dynamic module packaging; `STATIC` under `SKY_MODULE_STATIC` / iOS) exposing a stable C-ABI so cross-DLL allocations and static-init allocations always resolve to one process-wide heap.
  - Implement a custom, zero-third-party, low-footprint concurrent general heap `SkySlabHeap` (16 KiB Small Spans for `<= 2048 B`, 64 KiB Medium Spans for `<= 32 KiB`, direct `VirtualMemory` for Large, bounded `<= 93 KiB/thread` TLS batch cache, 3-level lock-free `PageMap`, and sharded `ChunkPool`).
  - Automatically generate and attach a unique per-target hidden-visibility `operator new`/`delete` stub (passing `CMakeSourceOwnership`, opt-out via `SKY_OVERRIDE_GLOBAL_NEW`, auto-bypassed under ASan) that tags allocations with the calling module's ID and active TLS `SKY_MEM_TAG_SCOPE`, backed by a 2-byte/slot `SpanHeader` sidecar in Profile/Develop (0 bytes in Shipping) so cross-module frees accurately debit the original allocating module.
  - Add lock-free per-thread delta-shard `MemoryTracker` folding per-module and per-tag stats once per frame into `BudgetRegistry::CPU_RAM`, Tracy (`TracyAllocN`/`TracyFreeN`/`TracyPlot`), and `BudgetPressureState` / OS low-memory trim hooks.
  - **BREAKING**: Replace legacy `SystemAllocator` null-impl and `SKY_ALLOCATOR` macro with `SkyMemory`-backed `SystemAllocator`/`AlignMalloc` and over-alignment-aware `SKY_DECLARE_POOL_ALLOCATOR`.
- **Stage 3 — L2 Multithreaded Specialized Allocators & Thread Context**:
  - Add `ThreadMemoryContext` (auto-initialized/cleaned across engine worker threads and OS threads) hosting double-bank `ThreadScratchArena` + RAII `ScratchScope` + non-virtual `ScratchVector`/`ScratchHashMap`/`FrameVector`.
  - Add N-buffered `RingFrameAllocator` for lock-free parallel production and pipelined multi-frame retirement across Main/Worker/Render threads.
  - Add lock-free `ConcurrentObjectPool<T>` (64 KiB aligned slabs, intrusive freelist, ABA-free owner-slab MPSC remote free, orphan slab adoption, empty slab reclamation).
  - Add `VirtualLinearArena` / `AtomicVirtualLinearArena` and harden `TLSFSubAllocator` as a parameterized offset-only O(1) sub-allocator, with ASan region poisoning annotations across all custom arenas and pools.
- **Stage 4 — Engine Hot-Path Adoption & Diagnostics**:
  - Migrate `ThreadPool::TaskNode` onto `ConcurrentObjectPool<TaskNode>` (removing `nodePoolLock`) and attach `ThreadMemoryContext` in `ThreadPool::WorkerLoop`.
  - Migrate `NameAllocator` / `NameDataBase` to `VirtualLinearArena`, `Jolt` (`JoltBackend` / `JoltWorld`) to `SkyMemory` + arena-backed `SkyJoltTempAllocator`, `Recast` (`rcAllocSetCustom`) and `Aurora Vulkan` (`VkAllocationCallbacks`) to `SkyMemory`, and frame hot paths in `Aurora` RDG/Encode, `ParticleKernels`, and `Network::ReplicationHost` to `ThreadScratchArena` / `RingFrameAllocator`.
  - Add opt-in page-guard `--mem-stomp` debugging mode and console commands `mem.dump` and `mem.trim`.

## Capabilities

### New Capabilities
<!-- All capabilities extend the 20 canonical domains in openspec/README.md (`core` and `build`). -->

### Modified Capabilities
- `core`: Update `Frame-Scoped Bump Allocation, Generic Curve Evaluation & Deterministic UUID v5` (zero-atomic single-threaded `FrameAllocator`, address-aligned/oversize/non-churning `LinearStorage`, no-throw arena container adapters, retire unused `std::pmr` aliases), update `Engine ThreadPool, Bounded TaskDispatcher & Explicit Completion Protocol` (`ConcurrentObjectPool<TaskNode>` + worker `ThreadMemoryContext` lifecycle), update `Decentralized CVars, CommandShell & Toolkit-Independent Console Frontends` (`mem.dump` and `mem.trim`), and add L0 `VirtualMemory`, L1 `SkyMemory`/`SkySlabHeap`/`MemoryTracker` (`BudgetRegistry::CPU_RAM`, Tracy, pressure trim, `--mem-stomp`), L2 multithreaded allocators (`ThreadScratchArena`, `RingFrameAllocator`, `ConcurrentObjectPool`, `VirtualLinearArena`, `TLSFSubAllocator`), and `SmallVector`/`SpinLock` hardening.
- `build`: Add conditional `SHARED`/`STATIC` `SkyMemory` anchor target rules and unique per-target generated `operator new`/`delete` module-stub injection compliant with `CMakeSourceOwnership`, `SKY_OVERRIDE_GLOBAL_NEW`, and ASan auto-bypass.

## Impact

- **Build & Packaging**: `cmake/options.cmake`, `cmake/functions.cmake`, `engine/core/CMakeLists.txt` (adds `SkyMemory` anchor target and generated per-target module stubs under `${CMAKE_CURRENT_BINARY_DIR}`), plus regression coverage in `CMakeSourceOwnership`.
- **Core & Async**: `engine/core/include/core/memory/*`, `engine/core/src/memory/*`, `engine/core/platform/{windows,unix,macos}/memory/*`, `engine/core/include/core/template/{SmallVector,SpinLock,ObjectPool}.h`, `engine/core/include/core/std/Container.h` (removed/retired), `engine/core/src/async/ThreadPool.cpp`, `engine/core/src/name/NameAllocator.{h,cpp}`, `engine/core/src/name/NameDataBase.{h,cpp}`.
- **Framework & Console**: `engine/framework/src/application/Application.cpp` (per-frame `MemoryManager::TickFrame()` & `RingFrameAllocator` epoch advance), `engine/framework/src/budget/BudgetCoordinator.cpp` (CPU RAM sync & pressure trim callbacks), console command registration for `mem.dump` / `mem.trim`.
- **Subsystems & Plugins (Stage 4)**: `plugins/jolt/adaptor/src/backend/{JoltBackend.cpp,JoltWorld.h}`, `plugins/recast`, `engine/aurora/rhi/vulkan`, `engine/aurora/pipeline`, `engine/particle/core`, `engine/network/core`.
- **Tests**: New headless CPU test suites and micro-benchmarks in `CoreTest` (including cross-DLL allocation/deallocation + module-attribution probe, 16-thread stress tests, ASan poisoning tests, and `VirtualMemory` tests).
