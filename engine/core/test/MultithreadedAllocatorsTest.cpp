//
// Created on 2026/12/20.
//

#include <core/async/ThreadPool.h>
#include <core/memory/ArenaContainers.h>
#include <core/memory/ConcurrentObjectPool.h>
#include <core/memory/Memory.h>
#include <core/memory/RingFrameAllocator.h>
#include <core/memory/ScratchArena.h>
#include <core/memory/TLSFAllocator.h>
#include <core/memory/VirtualLinearArena.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace sky;

namespace {

    struct alignas(64) PooledRecord {
        uint64_t magic = 0;
        uint64_t seq   = 0;
        uint8_t  pad[48]{};
    };

    void BuildHelperUsingConflictBank(ScratchArena &outArena, uint32_t count, uint32_t *&outPtr)
    {
        // Automatically acquires the non-conflicting bank so rewinding tmp never clobbers outArena.
        ScratchScope tmp = AcquireScratch(&outArena);
        ASSERT_NE(&tmp.Arena(), &outArena);

        auto scratchVec = MakeScratchVector<uint32_t>(tmp);
        scratchVec.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            scratchVec.push_back(i * 3u + 7u);
        }

        outPtr = outArena.AllocateArray<uint32_t>(count);
        ASSERT_NE(outPtr, nullptr);
        std::memcpy(outPtr, scratchVec.data(), count * sizeof(uint32_t));
    }

} // namespace

TEST(ThreadScratchArenaTest, DoubleBankNonAliasingAndOversizeRewind)
{
    ScratchScope outer = AcquireScratch();
    uint32_t    *out   = nullptr;
    BuildHelperUsingConflictBank(outer.Arena(), 512, out);
    ASSERT_NE(out, nullptr);
    for (uint32_t i = 0; i < 512; ++i) {
        ASSERT_EQ(out[i], i * 3u + 7u);
    }

    // Oversize allocation (> 64 KiB) with 128-byte alignment inside nested scope.
    {
        ScratchScope inner = AcquireScratch(&outer.Arena());
        void        *big   = inner.Allocate(256 * 1024, 128);
        ASSERT_NE(big, nullptr);
        ASSERT_EQ(reinterpret_cast<uintptr_t>(big) % 128u, 0u);
        std::memset(big, 0x7E, 256 * 1024);

        auto map = MakeScratchHashMap<int, int>(inner);
        for (int i = 0; i < 64; ++i) {
            map[i] = i * i;
        }
        ASSERT_EQ(map[63], 63 * 63);
    }

    // Outer output remains completely intact after inner scope rewind.
    for (uint32_t i = 0; i < 512; ++i) {
        ASSERT_EQ(out[i], i * 3u + 7u);
    }

    ThreadMemoryContext::FlushCurrentThread();
}

TEST(ThreadScratchArenaTest, MultiChunkSpillRewindAndInvalidAlignment)
{
    ScratchScope outer = AcquireScratch();
    ASSERT_EQ(outer.Allocate(64, 3), nullptr);
    ASSERT_EQ(outer.Allocate(64, 48), nullptr);
    ASSERT_EQ(outer.AllocateArray<uint64_t>(SIZE_MAX), nullptr);
    ASSERT_NE(outer.Allocate(16, 0), nullptr);

    auto *guard = outer.AllocateArray<uint64_t>(16);
    ASSERT_NE(guard, nullptr);
    for (uint64_t i = 0; i < 16; ++i) {
        guard[i] = 0xABCD0000ULL + i;
    }

    ScratchArena &arena = outer.Arena();
    ASSERT_EQ(arena.GetActiveChunkCount(), 1u);

    // Spill across multiple 64 KiB chunks on the same bank, then rewind across chunk boundaries.
    {
        ScratchScope spilled(arena);
        for (int i = 0; i < 4; ++i) {
            void *blk = spilled.Allocate(40 * 1024, 64);
            ASSERT_NE(blk, nullptr);
            ASSERT_EQ(reinterpret_cast<uintptr_t>(blk) % 64u, 0u);
            std::memset(blk, 0x3C + i, 40 * 1024);
        }
        ASSERT_GE(arena.GetActiveChunkCount(), 3u);

        auto text = MakeScratchString(spilled);
        text.append("skyengine-scratch-spill");
        ASSERT_EQ(text, "skyengine-scratch-spill");

        // Verify ScratchScope move transfer does not double-rewind or drop checkpoint.
        ScratchScope moved(std::move(spilled));
        ASSERT_NE(moved.Allocate(128, 16), nullptr);
    }

    ASSERT_EQ(arena.GetActiveChunkCount(), 1u);
    for (uint64_t i = 0; i < 16; ++i) {
        ASSERT_EQ(guard[i], 0xABCD0000ULL + i);
    }

    // Re-allocating in the rewound chunk must succeed cleanly.
    auto *reused = outer.AllocateArray<uint64_t>(32);
    ASSERT_NE(reused, nullptr);
    std::memset(reused, 0x5A, 32 * sizeof(uint64_t));

    // Verify Reset clears used/peak counters on a standalone arena.
    ScratchArena standalone;
    ASSERT_NE(standalone.Allocate(1024, 16), nullptr);
    ASSERT_GE(standalone.GetUsedBytes(), 1024u);
    ASSERT_GE(standalone.GetPeakBytes(), 1024u);
    standalone.Reset();
    ASSERT_EQ(standalone.GetUsedBytes(), 0u);
    ASSERT_EQ(standalone.GetPeakBytes(), 0u);
}

TEST(RingFrameAllocatorTest, EightThreadPipelinedProductionAndRetirement)
{
    RingFrameAllocator ring(3);

    constexpr int kWorkers = 8;
    constexpr int kFrames  = 6;
    constexpr int kAllocs  = 128;

    std::vector<std::vector<uint64_t *>> frameRecords(kFrames);

    for (int f = 0; f < kFrames; ++f) {
        const uint64_t epoch = static_cast<uint64_t>(f);

        // Retire frame (f - 3) before reusing its slot while frames (f - 1) and (f - 2) stay readable.
        if (f >= 3) {
            const uint64_t retireEpoch = static_cast<uint64_t>(f - 3);
            for (const uint64_t *p : frameRecords[f - 3]) {
                ASSERT_EQ(*p, retireEpoch);
            }
            ring.EndFrame(retireEpoch);
            ASSERT_EQ(ring.GetSlotChunkCount(retireEpoch), 0u);
            frameRecords[f - 3].clear();
        }

        std::vector<std::vector<uint64_t *>> perThread(kWorkers);
        std::vector<std::thread>             workers;
        workers.reserve(kWorkers);
        for (int w = 0; w < kWorkers; ++w) {
            workers.emplace_back([&, w, epoch]() {
                perThread[w].reserve(kAllocs);
                for (int i = 0; i < kAllocs; ++i) {
                    auto *val = ring.Construct<uint64_t>(epoch, epoch);
                    ASSERT_NE(val, nullptr);
                    perThread[w].push_back(val);
                    if (i == 0) {
                        void *big = ring.Allocate(epoch, 96 * 1024, 128);
                        ASSERT_NE(big, nullptr);
                        ASSERT_EQ(reinterpret_cast<uintptr_t>(big) % 128u, 0u);
                    }
                }
                auto vec = MakeFrameVector<int>(ring, epoch);
                for (int i = 0; i < 32; ++i) {
                    vec.push_back(i);
                }
                ASSERT_EQ(vec[31], 31);
            });
        }
        for (auto &t : workers) {
            t.join();
        }

        for (auto &pt : perThread) {
            frameRecords[f].insert(frameRecords[f].end(), pt.begin(), pt.end());
        }
        ASSERT_GT(ring.GetSlotChunkCount(epoch), 0u);
    }

    for (int f = kFrames - 3; f < kFrames; ++f) {
        for (const uint64_t *p : frameRecords[f]) {
            ASSERT_EQ(*p, static_cast<uint64_t>(f));
        }
        ring.EndFrame(static_cast<uint64_t>(f));
        ASSERT_EQ(ring.GetSlotChunkCount(static_cast<uint64_t>(f)), 0u);
    }
}

TEST(RingFrameAllocatorTest, InstanceIdReuseDoesNotCorruptSurvivingThreadCursor)
{
    auto ringA = std::make_unique<RingFrameAllocator>(3);

    std::atomic<uint32_t> phase{0};
    std::atomic<uint32_t> workerDonePhase{0};
    uint64_t             *workerPtrA = nullptr;
    uint64_t             *workerPtrB = nullptr;
    RingFrameAllocator   *activeRing = ringA.get();

    std::thread survivingWorker([&]() {
        // Phase 1: populate thread cursor for ringA (instanceId slot).
        while (phase.load(std::memory_order_acquire) < 1u) {
            std::this_thread::yield();
        }
        workerPtrA = activeRing->Construct<uint64_t>(0, 0x1111222233334444ULL);
        ASSERT_NE(workerPtrA, nullptr);
        workerDonePhase.store(1u, std::memory_order_release);

        // Phase 2: ringA has been destroyed and ringB reused its instanceId slot.
        while (phase.load(std::memory_order_acquire) < 2u) {
            std::this_thread::yield();
        }
        workerPtrB = activeRing->Construct<uint64_t>(0, 0x5555666677778888ULL);
        ASSERT_NE(workerPtrB, nullptr);
        workerDonePhase.store(2u, std::memory_order_release);
    });

    auto *mainPtrA = ringA->Construct<uint64_t>(0, 0xAAAABBBBCCCCDDDDULL);
    ASSERT_NE(mainPtrA, nullptr);
    phase.store(1u, std::memory_order_release);
    while (workerDonePhase.load(std::memory_order_acquire) < 1u) {
        std::this_thread::yield();
    }
    ASSERT_EQ(*mainPtrA, 0xAAAABBBBCCCCDDDDULL);
    ASSERT_EQ(*workerPtrA, 0x1111222233334444ULL);

    // Destroy ringA and immediately construct ringB so instanceId is recycled while worker is still alive.
    ringA.reset();
    auto ringB = std::make_unique<RingFrameAllocator>(3);
    activeRing = ringB.get();

    auto *mainPtrB = ringB->Construct<uint64_t>(0, 0x9999888877776666ULL);
    ASSERT_NE(mainPtrB, nullptr);
    phase.store(2u, std::memory_order_release);
    while (workerDonePhase.load(std::memory_order_acquire) < 2u) {
        std::this_thread::yield();
    }
    survivingWorker.join();

    // Both threads must have allocated fresh chunks from ringB rather than reusing ringA's freed cursors.
    ASSERT_GE(ringB->GetSlotChunkCount(0), 2u);
    ASSERT_EQ(*mainPtrB, 0x9999888877776666ULL);
    ASSERT_EQ(*workerPtrB, 0x5555666677778888ULL);
    ringB->EndFrame(0);
    ASSERT_EQ(ringB->GetSlotChunkCount(0), 0u);
}

TEST(RingFrameAllocatorTest, AdvanceFrameAllocateCurrentEpochViewAndFrameString)
{
    RingFrameAllocator ring(3);
    ASSERT_EQ(ring.GetSlotCount(), 3u);
    ASSERT_EQ(ring.GetCurrentEpoch(), 0u);
    ASSERT_EQ(ring.Allocate(0, 64, 3), nullptr);
    ASSERT_EQ(ring.AllocateArray<uint64_t>(0, SIZE_MAX), nullptr);
    ASSERT_NE(ring.Allocate(0, 16, 0), nullptr);
    ring.EndFrame(0);

    ASSERT_EQ(ring.View(0), ring.CurrentView());
    ASSERT_FALSE(ring.View(0) == ring.View(1));

    std::vector<uint64_t *> records(6, nullptr);
    for (uint64_t f = 0; f < 6; ++f) {
        ASSERT_EQ(ring.GetCurrentEpoch(), f);
        ASSERT_EQ(ring.GetSlotChunkCount(f), 0u);

        auto *val = static_cast<uint64_t *>(ring.AllocateCurrent(sizeof(uint64_t), alignof(uint64_t)));
        ASSERT_NE(val, nullptr);
        *val       = 0xF00D0000ULL + f;
        records[f] = val;

        auto text = MakeFrameString(ring, f);
        text.append("frame-");
        text.append(std::to_string(f));
        const std::string expected = "frame-" + std::to_string(f);
        ASSERT_EQ(text, expected.c_str());

        ASSERT_GE(ring.GetSlotChunkCount(f), 1u);
        ASSERT_GE(ring.GetSlotApproxBytes(f), RingFrameAllocator::kChunkUsableBytes);

        // Previous in-flight frames must still hold intact values.
        const uint64_t oldestLive = f >= 2u ? (f - 2u) : 0u;
        for (uint64_t live = oldestLive; live <= f; ++live) {
            ASSERT_EQ(*records[live], 0xF00D0000ULL + live);
        }

        if (f + 1u < 6u) {
            const uint64_t nextEpoch = ring.AdvanceFrame();
            ASSERT_EQ(nextEpoch, f + 1u);
        }
    }
}

TEST(ConcurrentObjectPoolTest, SixteenThreadProducerConsumerAndOrphanAdoption)
{
    ConcurrentObjectPool<PooledRecord> pool(MemoryTag::Async);

    // Phase 1: producer thread allocates objects and exits while objects are still live.
    std::vector<PooledRecord *> orphaned;
    orphaned.reserve(256);
    {
        std::thread shortLived([&]() {
            for (uint64_t i = 0; i < 256; ++i) {
                auto *rec = pool.Allocate();
                ASSERT_NE(rec, nullptr);
                ASSERT_EQ(reinterpret_cast<uintptr_t>(rec) % 64u, 0u);
                rec->magic = 0xCAFEBABEULL;
                rec->seq   = i;
                orphaned.push_back(rec);
            }
        });
        shortLived.join();
    }
#if SKY_USE_CUSTOM_MEMORY
    ASSERT_GE(pool.GetActiveSlabCount(), 1u);
#endif

    for (uint64_t i = 0; i < 256; ++i) {
        ASSERT_EQ(orphaned[i]->magic, 0xCAFEBABEULL);
        ASSERT_EQ(orphaned[i]->seq, i);
        pool.Free(orphaned[i]);
    }
#if SKY_USE_CUSTOM_MEMORY
    ASSERT_GE(pool.TrimOrphans(), 1u);
#else
    ASSERT_EQ(pool.TrimOrphans(), 0u);
#endif
    ASSERT_EQ(pool.GetActiveSlabCount(), 0u);

    // Phase 2: 16 threads concurrent producer-consumer MPSC remote free stress.
    constexpr int kProducers = 8;
    constexpr int kConsumers = 8;
    constexpr int kSlots     = 256;
    constexpr int kRounds    = 60;

    std::vector<std::atomic<PooledRecord *>> ring(static_cast<size_t>(kProducers * kSlots));
    for (auto &s : ring) {
        s.store(nullptr, std::memory_order_relaxed);
    }

    std::vector<std::thread> threads;
    threads.reserve(kProducers + kConsumers);

    for (int p = 0; p < kProducers; ++p) {
        threads.emplace_back([&, p]() {
            for (int r = 0; r < kRounds; ++r) {
                for (int i = 0; i < kSlots; ++i) {
                    auto *rec = pool.Allocate();
                    ASSERT_NE(rec, nullptr);
                    ASSERT_EQ(reinterpret_cast<uintptr_t>(rec) % 64u, 0u);
                    rec->magic = 0x1234567890ABCDEFULL;
                    rec->seq   = static_cast<uint64_t>(p * 100000 + r * kSlots + i);

                    auto &slot = ring[static_cast<size_t>(p * kSlots + i)];
                    while (slot.load(std::memory_order_acquire) != nullptr) {
                        std::this_thread::yield();
                    }
                    slot.store(rec, std::memory_order_release);
                }
            }
        });
    }

    for (int c = 0; c < kConsumers; ++c) {
        threads.emplace_back([&, c]() {
            int doneCount = 0;
            while (doneCount < kRounds * kSlots) {
                for (int i = 0; i < kSlots; ++i) {
                    auto &slot = ring[static_cast<size_t>(c * kSlots + i)];
                    auto *rec  = slot.load(std::memory_order_acquire);
                    if (rec != nullptr) {
                        ASSERT_EQ(rec->magic, 0x1234567890ABCDEFULL);
                        slot.store(nullptr, std::memory_order_release);
                        pool.Free(rec);
                        ++doneCount;
                    }
                }
                if (doneCount < kRounds * kSlots) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto &t : threads) {
        t.join();
    }
    pool.TrimOrphans();
    ASSERT_EQ(pool.GetActiveSlabCount(), 0u);
}

TEST(ConcurrentObjectPoolTest, HighThreadCountBucketCollisionAndConcurrentDestroy)
{
    // Phase 1: > 128 distinct threads force fastBuckets[tid & 127] hash collisions + cross-thread frees.
    {
        ConcurrentObjectPool<PooledRecord> pool(MemoryTag::Async);
        pool.DeallocateRaw(nullptr);
        pool.Free(nullptr);

        constexpr int kWaves          = 4;
        constexpr int kThreadsPerWave = 40; // 160 total threads > 128 fastBuckets entries
        constexpr int kItemsPerThread = 24;

        std::vector<PooledRecord *> handoff;
        SpinLock                    handoffLock;

        for (int wave = 0; wave < kWaves; ++wave) {
            std::vector<std::thread> workers;
            workers.reserve(kThreadsPerWave);
            for (int t = 0; t < kThreadsPerWave; ++t) {
                workers.emplace_back([&, wave, t]() {
                    std::vector<PooledRecord *> local;
                    local.reserve(kItemsPerThread);
                    for (int i = 0; i < kItemsPerThread; ++i) {
                        auto *rec = pool.Allocate();
                        ASSERT_NE(rec, nullptr);
                        ASSERT_EQ(reinterpret_cast<uintptr_t>(rec) % 64u, 0u);
                        rec->magic = 0xBEEF0000ULL | static_cast<uint64_t>(wave);
                        rec->seq   = static_cast<uint64_t>(t * kItemsPerThread + i);
                        local.push_back(rec);
                    }
                    for (int i = 0; i < kItemsPerThread / 2; ++i) {
                        pool.Free(local[static_cast<size_t>(i)]);
                    }
                    handoffLock.lock();
                    for (int i = kItemsPerThread / 2; i < kItemsPerThread; ++i) {
                        handoff.push_back(local[static_cast<size_t>(i)]);
                    }
                    handoffLock.unlock();
                });
            }
            for (auto &w : workers) {
                w.join();
            }

            // Free handed-off objects from the main thread to exercise remoteFree & orphan draining.
            for (auto *rec : handoff) {
                ASSERT_EQ(rec->magic, 0xBEEF0000ULL | static_cast<uint64_t>(wave));
                pool.Free(rec);
            }
            handoff.clear();
            pool.TrimOrphans();
        }
        ASSERT_EQ(pool.GetActiveSlabCount(), 0u);
    }

    // Phase 2: destroy pool immediately as worker threads exit and trigger OS TLS detach hooks.
    for (int round = 0; round < 24; ++round) {
        auto                     pool = std::make_unique<ConcurrentObjectPool<PooledRecord>>(MemoryTag::Core);
        constexpr int            kWorkers = 8;
        std::atomic<int>         readyToExit{0};
        std::vector<std::thread> workers;
        workers.reserve(kWorkers);

        for (int w = 0; w < kWorkers; ++w) {
            workers.emplace_back([&pool, &readyToExit, w]() {
                std::vector<PooledRecord *> items;
                items.reserve(16);
                for (int i = 0; i < 16; ++i) {
                    auto *rec = pool->Allocate();
                    ASSERT_NE(rec, nullptr);
                    rec->magic = 0xD1E50000ULL + static_cast<uint64_t>(w);
                    items.push_back(rec);
                }
                for (auto *rec : items) {
                    pool->Free(rec);
                }
                // User work on pool is done; thread now races into OS TLS CleanupThreadState -> OnThreadDetach.
                readyToExit.fetch_add(1, std::memory_order_release);
            });
        }

        while (readyToExit.load(std::memory_order_acquire) < kWorkers) {
            std::this_thread::yield();
        }
        pool.reset();

        for (auto &w : workers) {
            w.join();
        }
    }
}

TEST(VirtualLinearArenaTest, StablePointersAcrossCommitBoundariesAndAtomicAppend)
{
    VirtualLinearArena arena(4 * 1024 * 1024, 64 * 1024);
    ASSERT_TRUE(arena.IsValid());

    auto *first = static_cast<uint64_t *>(arena.Allocate(sizeof(uint64_t), 8));
    ASSERT_NE(first, nullptr);
    *first = 0xDEADBEEF11223344ULL;

    // Grow across several 64 KiB commit steps.
    for (int i = 0; i < 16; ++i) {
        void *block = arena.Allocate(32 * 1024, 64);
        ASSERT_NE(block, nullptr);
        ASSERT_EQ(reinterpret_cast<uintptr_t>(block) % 64u, 0u);
    }

    // First pointer remains valid and unchanged without relocation.
    ASSERT_EQ(*first, 0xDEADBEEF11223344ULL);
    ASSERT_GE(arena.GetCommittedBytes(), 512u * 1024u);

    arena.Reset(true);
    ASSERT_EQ(arena.GetUsedBytes(), 0u);
    ASSERT_EQ(arena.GetCommittedBytes(), 64u * 1024u);

    // Concurrent atomic append test.
    AtomicVirtualLinearArena atomicArena(8 * 1024 * 1024, 64 * 1024);
    ASSERT_TRUE(atomicArena.IsValid());

    constexpr int kThreads = 8;
    constexpr int kItems   = 512;

    std::vector<std::vector<uint64_t *>> pointers(kThreads);
    std::vector<std::thread>             workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            pointers[t].reserve(kItems);
            for (int i = 0; i < kItems; ++i) {
                auto *p = static_cast<uint64_t *>(atomicArena.Allocate(64, 64));
                ASSERT_NE(p, nullptr);
                ASSERT_EQ(reinterpret_cast<uintptr_t>(p) % 64u, 0u);
                *p = static_cast<uint64_t>(t * 10000 + i);
                pointers[t].push_back(p);
            }
        });
    }
    for (auto &w : workers) {
        w.join();
    }

    for (int t = 0; t < kThreads; ++t) {
        for (int i = 0; i < kItems; ++i) {
            ASSERT_EQ(*pointers[t][i], static_cast<uint64_t>(t * 10000 + i));
        }
    }
}

TEST(VirtualLinearArenaTest, OverGranularityAlignmentMoveRewindAndBounds)
{
    // Overflowing reserve/commit sizes must fail cleanly instead of wrapping around.
    VirtualLinearArena overflowArena(SIZE_MAX, 64 * 1024);
    ASSERT_FALSE(overflowArena.IsValid());
    ASSERT_EQ(overflowArena.Allocate(64, 8), nullptr);

    AtomicVirtualLinearArena overflowAtomic(SIZE_MAX, 64 * 1024);
    ASSERT_FALSE(overflowAtomic.IsValid());
    ASSERT_EQ(overflowAtomic.Allocate(64, 8), nullptr);

    VirtualLinearArena arena(4 * 1024 * 1024, 64 * 1024);
    ASSERT_TRUE(arena.IsValid());
    ASSERT_EQ(arena.Allocate(64, 3), nullptr);
    ASSERT_EQ(arena.AllocateArray<uint64_t>(SIZE_MAX), nullptr);
    ASSERT_NE(arena.Allocate(16, 0), nullptr);

    // Over-granularity alignments (> 64 KiB) must align real addresses, not just relative offsets.
    void *a128 = arena.Allocate(1024, 128 * 1024);
    ASSERT_NE(a128, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(a128) % (128u * 1024u), 0u);
    *static_cast<uint64_t *>(a128) = 0x12801280ULL;

    const size_t rewindMark = arena.GetUsedBytes();
    void        *a256       = arena.Allocate(2048, 256 * 1024);
    ASSERT_NE(a256, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(a256) % (256u * 1024u), 0u);

    // RewindTo restores previous watermark and ignores forward targets.
    arena.RewindTo(rewindMark);
    ASSERT_EQ(arena.GetUsedBytes(), rewindMark);
    arena.RewindTo(rewindMark + 4096u);
    ASSERT_EQ(arena.GetUsedBytes(), rewindMark);
    ASSERT_EQ(*static_cast<uint64_t *>(a128), 0x12801280ULL);

    // Exhausting reserved capacity fails cleanly without mutating usedBytes.
    ASSERT_EQ(arena.Allocate(arena.GetReservedBytes() + 1u, 16), nullptr);
    ASSERT_EQ(arena.GetUsedBytes(), rewindMark);

    // Move construction and move assignment transfer backing without relocating pointers.
    uint8_t           *origBase = arena.GetBase();
    VirtualLinearArena movedCtor(std::move(arena));
    ASSERT_FALSE(arena.IsValid());
    ASSERT_TRUE(movedCtor.IsValid());
    ASSERT_EQ(movedCtor.GetBase(), origBase);
    ASSERT_EQ(*static_cast<uint64_t *>(a128), 0x12801280ULL);

    VirtualLinearArena movedAssign(128 * 1024, 64 * 1024);
    movedAssign = std::move(movedCtor);
    ASSERT_FALSE(movedCtor.IsValid());
    ASSERT_TRUE(movedAssign.IsValid());
    ASSERT_EQ(movedAssign.GetBase(), origBase);
    ASSERT_EQ(*static_cast<uint64_t *>(a128), 0x12801280ULL);

    // AtomicVirtualLinearArena over-granularity alignment + outOffset verification.
    AtomicVirtualLinearArena atomicArena(4 * 1024 * 1024, 64 * 1024);
    ASSERT_TRUE(atomicArena.IsValid());
    ASSERT_EQ(atomicArena.Allocate(64, 5), nullptr);
    ASSERT_NE(atomicArena.Allocate(16, 0), nullptr);

    size_t offset256 = 0;
    void  *p256      = atomicArena.Allocate(1024, 256 * 1024, &offset256);
    ASSERT_NE(p256, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(p256) % (256u * 1024u), 0u);
    ASSERT_EQ(static_cast<uint8_t *>(p256), atomicArena.GetBase() + offset256);
}

TEST(TLSFSubAllocatorTest, ParameterizedCapacityAlignmentCoalescingAndStats)
{
    TLSFSubAllocator alloc;
    ASSERT_TRUE(alloc.Init({.capacity = 16ULL * 1024 * 1024, .minBlockSize = 256}));

    std::vector<TLSFSubAllocator::Allocation> active;
    for (int i = 0; i < 64; ++i) {
        const uint64_t sz    = static_cast<uint64_t>(512 + (i % 7) * 4096);
        const uint64_t align = (i % 2 == 0) ? 256u : 4096u;
        const auto     a     = alloc.Allocate(sz, align);
        ASSERT_TRUE(a.IsValid());
        ASSERT_EQ(a.offset % align, 0u);
        ASSERT_EQ(a.size, sz);
        active.push_back(a);
    }

    const auto midStats = alloc.GetStats();
    ASSERT_EQ(midStats.allocationCount, 64u);
    ASSERT_GT(midStats.usedBytes, 0u);

    // Free in scrambled order (evens first, then odds) to stress bidirectional coalescing.
    for (size_t i = 0; i < active.size(); i += 2) {
        ASSERT_TRUE(alloc.Free(active[i]));
    }
    for (size_t i = 1; i < active.size(); i += 2) {
        ASSERT_TRUE(alloc.Free(active[i]));
    }

    const auto endStats = alloc.GetStats();
    ASSERT_EQ(endStats.allocationCount, 0u);
    ASSERT_EQ(endStats.usedBytes, 0u);
    ASSERT_EQ(endStats.largestFreeBlock, 16ULL * 1024 * 1024);

    // Entire capacity must be re-allocatable as one contiguous block.
    const auto full = alloc.Allocate(16ULL * 1024 * 1024, 256);
    ASSERT_TRUE(full.IsValid());
    ASSERT_EQ(full.offset, 0u);
    ASSERT_TRUE(alloc.Free(full));
}

TEST(TLSFSubAllocatorTest, ErrorPathsPreserveStateAndRejectInvalidFrees)
{
    // Uninitialized allocator rejects allocations and frees safely.
    TLSFSubAllocator uninit;
    ASSERT_FALSE(uninit.Allocate(64, 16).IsValid());
    ASSERT_FALSE(uninit.Free(TLSFSubAllocator::Allocation{}));

    // Invalid Init descriptors fail cleanly.
    ASSERT_FALSE(uninit.Init({.capacity = 0, .minBlockSize = 256}));
    ASSERT_FALSE(uninit.Init({.capacity = 1024 * 1024, .minBlockSize = 8}));
    ASSERT_FALSE(uninit.Init({.capacity = 1024 * 1024, .minBlockSize = 24}));
    ASSERT_FALSE(uninit.Init({.capacity = (1ULL << 50), .minBlockSize = 16}));

    // Valid init followed by failed re-init must preserve existing capacity and live allocations.
    TLSFSubAllocator alloc;
    ASSERT_TRUE(alloc.Init({.capacity = 1024ULL * 1024, .minBlockSize = 256}));
    const auto live = alloc.Allocate(4096, 256);
    ASSERT_TRUE(live.IsValid());

    ASSERT_FALSE(alloc.Init({.capacity = (1ULL << 50), .minBlockSize = 16}));
    const auto preservedStats = alloc.GetStats();
    ASSERT_EQ(preservedStats.capacity, 1024ULL * 1024);
    ASSERT_EQ(preservedStats.allocationCount, 1u);
    ASSERT_EQ(preservedStats.usedBytes, 4096u);

    // Invalid Allocate arguments fail cleanly.
    ASSERT_FALSE(alloc.Allocate(0, 16).IsValid());
    ASSERT_FALSE(alloc.Allocate(256, 3).IsValid());
    ASSERT_FALSE(alloc.Allocate(2ULL * 1024 * 1024, 16).IsValid());

    // Invalid Free arguments (mismatched offset, mismatched size, out-of-range handle, double free) are rejected.
    auto badOffset = live;
    badOffset.offset += 256u;
    ASSERT_FALSE(alloc.Free(badOffset));

    auto badSize = live;
    badSize.size += 256u;
    ASSERT_FALSE(alloc.Free(badSize));

    auto badHandle   = live;
    badHandle.handle = 999999u;
    ASSERT_FALSE(alloc.Free(badHandle));

    ASSERT_TRUE(alloc.Free(live));
    ASSERT_FALSE(alloc.Free(live));

    // Reset reclaims active allocations back into one contiguous free region.
    ASSERT_TRUE(alloc.Allocate(64 * 1024, 256).IsValid());
    ASSERT_TRUE(alloc.Allocate(64 * 1024, 256).IsValid());
    alloc.Reset();
    const auto resetStats = alloc.GetStats();
    ASSERT_EQ(resetStats.allocationCount, 0u);
    ASSERT_EQ(resetStats.usedBytes, 0u);
    ASSERT_EQ(resetStats.largestFreeBlock, 1024ULL * 1024);
}

#if SKY_USE_CUSTOM_MEMORY
TEST(MultithreadedAllocatorsTest, SteadyStateFrameAndScratchZeroOsCommit)
{
    ThreadPool         pool(4);
    RingFrameAllocator ring(3);

    auto runFrame = [&](uint64_t epoch) {
        if (epoch >= 3u) {
            ring.EndFrame(epoch - 3u);
        }
        auto done = pool.Parallel(4, [&](uint32_t idx, uint32_t /*total*/, ThreadContext &) {
            ScratchScope scratch = AcquireScratch();
            auto         tmp     = MakeScratchVector<uint64_t>(scratch);
            tmp.reserve(128);
            for (uint64_t i = 0; i < 128; ++i) {
                tmp.push_back(epoch * 1000u + idx * 128u + i);
            }
            auto *frameBuf = ring.AllocateArray<uint64_t>(epoch, 64);
            ASSERT_NE(frameBuf, nullptr);
            for (uint64_t i = 0; i < 64; ++i) {
                frameBuf[i] = tmp[i];
            }
        });
        done.wait();
    };

    // Warm up ThreadPool workers, ScratchArena chunks, and RingFrameAllocator chunks.
    for (uint64_t f = 0; f < 10; ++f) {
        runFrame(f);
    }

    const auto     before          = MemoryManager::GetGlobalStats(true);
    const uint64_t beforePoolBytes = before.chunkPoolHotBytes + before.chunkPoolColdBytes + before.chunkPoolInUseBytes;
    for (uint64_t f = 10; f < 80; ++f) {
        runFrame(f);
    }
    const auto     after          = MemoryManager::GetGlobalStats(true);
    const uint64_t afterPoolBytes = after.chunkPoolHotBytes + after.chunkPoolColdBytes + after.chunkPoolInUseBytes;

    // Steady-state frame + scratch hot loop must require zero new OS chunk segments or large allocations.
    ASSERT_EQ(afterPoolBytes, beforePoolBytes);
    ASSERT_EQ(after.largeLiveBytes, before.largeLiveBytes);

    for (uint64_t f = 77; f < 80; ++f) {
        ring.EndFrame(f);
    }
}
#endif
