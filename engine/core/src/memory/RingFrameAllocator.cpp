//
// Created on 2026/12/20.
//

#include <core/memory/RingFrameAllocator.h>
#include <core/template/SpinLock.h>

#include <algorithm>

namespace sky {

    namespace {
        class RingInstanceRegistry : public Singleton<RingInstanceRegistry> {
        public:
            uint32_t AcquireInstance(uint32_t &outSerial) noexcept
            {
                lock.lock();
                uint32_t serial = nextSerial++;
                if (serial == 0u) {
                    serial = nextSerial++;
                }
                outSerial = serial;
                for (uint32_t i = 0; i < ThreadMemoryContext::kMaxRingInstances; ++i) {
                    if ((usedMask & (1u << i)) == 0u) {
                        usedMask |= (1u << i);
                        lock.unlock();
                        return i;
                    }
                }
                lock.unlock();
                return ThreadMemoryContext::kMaxRingInstances;
            }

            void ReleaseId(uint32_t id) noexcept
            {
                if (id >= ThreadMemoryContext::kMaxRingInstances) {
                    return;
                }
                lock.lock();
                usedMask &= ~(1u << id);
                lock.unlock();
            }

        private:
            SpinLock lock;
            uint32_t usedMask   = 0;
            uint32_t nextSerial = 1;
        };
    } // namespace

    RingFrameAllocator::RingFrameAllocator(uint32_t inSlotCount) noexcept
        : slotCount(std::clamp(inSlotCount, 2u, kMaxFrameSlots))
    {
        uint32_t serial = 1u;
        instanceId      = RingInstanceRegistry::Get()->AcquireInstance(serial);
        // Unique upper-32-bit instance serial prevents recycled instanceIds from reusing stale thread cursors.
        const uint64_t initialGen = (static_cast<uint64_t>(serial) << 32u) | 1ULL;
        for (uint32_t i = 0; i < kMaxFrameSlots; ++i) {
            slots[i].generation.store(initialGen, std::memory_order_relaxed);
        }
    }

    RingFrameAllocator::~RingFrameAllocator()
    {
        for (uint32_t i = 0; i < slotCount; ++i) {
            EndFrame(i);
        }
        RingInstanceRegistry::Get()->ReleaseId(instanceId);
    }

    void *RingFrameAllocator::AllocateOversize(FrameSlot &slot, size_t size, size_t alignment) noexcept
    {
        const size_t effectiveAlign = std::max<size_t>(alignment, alignof(OversizeHeader));
        const size_t headerSpan     = Align(sizeof(OversizeHeader), effectiveAlign);
        const size_t payloadBytes   = std::max<size_t>(size, 1u);
        if (headerSpan < sizeof(OversizeHeader) || payloadBytes > SIZE_MAX - headerSpan) {
            return nullptr;
        }
        const size_t totalBytes = headerSpan + payloadBytes;

        void *raw = MemoryManager::Alloc(totalBytes, effectiveAlign, MemoryTag::FrameArena);
        if (raw == nullptr) {
            return nullptr;
        }
        auto           *node = new (raw) OversizeHeader();
        OversizeHeader *head = slot.oversizeList.load(std::memory_order_relaxed);
        do {
            node->next = head;
        } while (!slot.oversizeList.compare_exchange_weak(head, node, std::memory_order_release, std::memory_order_relaxed));

        slot.approxBytes.fetch_add(size, std::memory_order_relaxed);
        return static_cast<uint8_t *>(raw) + headerSpan;
    }

    void *RingFrameAllocator::AllocateSlow(FrameSlot &slot, FrameSlotCursor *cursor, uint64_t gen, size_t size, size_t alignment) noexcept
    {
        if (size > kChunkUsableBytes || alignment > kChunkHeaderBytes) {
            return AllocateOversize(slot, size, alignment);
        }

        void *raw = MemoryManager::AllocChunk(kChunkBytes, MemoryTag::FrameArena);
        if (raw == nullptr) {
            return nullptr;
        }

        auto        *chunk = new (raw) ChunkHeader();
        ChunkHeader *head  = slot.chunkList.load(std::memory_order_relaxed);
        do {
            chunk->next = head;
        } while (!slot.chunkList.compare_exchange_weak(head, chunk, std::memory_order_release, std::memory_order_relaxed));

        slot.chunkCount.fetch_add(1u, std::memory_order_relaxed);
        slot.approxBytes.fetch_add(kChunkUsableBytes, std::memory_order_relaxed);

        uint8_t *base = static_cast<uint8_t *>(raw) + kChunkHeaderBytes;
        SKY_ASAN_POISON(base + size, kChunkUsableBytes - size);
        if (cursor != nullptr) {
            cursor->cur        = base + size;
            cursor->end        = base + kChunkUsableBytes;
            cursor->generation = gen;
        }
        return base;
    }

    void *RingFrameAllocator::Allocate(uint64_t epoch, size_t size, size_t alignment) noexcept
    {
        if (alignment == 0u) {
            alignment = 1u;
        }
        if ((alignment & (alignment - 1u)) != 0u) [[unlikely]] {
            return nullptr;
        }

        const uint32_t slotIdx = static_cast<uint32_t>(epoch % slotCount);
        auto          &slot    = slots[slotIdx];
        const uint64_t gen     = slot.generation.load(std::memory_order_acquire);

        FrameSlotCursor *cursor = nullptr;
        if (instanceId < ThreadMemoryContext::kMaxRingInstances) [[likely]] {
            auto &ctx = ThreadMemoryContext::Current();
            cursor    = &ctx.frameCursors[instanceId][slotIdx];
            if (cursor->generation != gen) [[unlikely]] {
                cursor->cur        = nullptr;
                cursor->end        = nullptr;
                cursor->generation = gen;
            }
            if (cursor->cur != nullptr) [[likely]] {
                const uintptr_t curAddr = reinterpret_cast<uintptr_t>(cursor->cur);
                const uintptr_t aligned = Align(curAddr, static_cast<uintptr_t>(alignment));
                const uintptr_t next    = aligned + size;
                if (aligned >= curAddr && next >= aligned && next <= reinterpret_cast<uintptr_t>(cursor->end)) [[likely]] {
                    cursor->cur = reinterpret_cast<uint8_t *>(next);
                    if (size > 0u) {
                        SKY_ASAN_UNPOISON(reinterpret_cast<void *>(aligned), size);
                    }
                    return reinterpret_cast<void *>(aligned);
                }
            }
        }
        return AllocateSlow(slot, cursor, gen, size, alignment);
    }

    void RingFrameAllocator::EndFrame(uint64_t epoch) noexcept
    {
        const uint32_t slotIdx = static_cast<uint32_t>(epoch % slotCount);
        auto          &slot    = slots[slotIdx];

        // Bumping generation lazily invalidates all worker thread cursors for this slot.
        slot.generation.fetch_add(1u, std::memory_order_acq_rel);

        ChunkHeader *chunks = slot.chunkList.exchange(nullptr, std::memory_order_acq_rel);
        while (chunks != nullptr) {
            ChunkHeader *next = chunks->next;
            SKY_ASAN_UNPOISON(chunks, kChunkBytes);
            MemoryManager::FreeChunk(chunks, kChunkBytes, MemoryTag::FrameArena);
            chunks = next;
        }

        OversizeHeader *oversize = slot.oversizeList.exchange(nullptr, std::memory_order_acq_rel);
        while (oversize != nullptr) {
            OversizeHeader *next = oversize->next;
            MemoryManager::Free(oversize);
            oversize = next;
        }

        slot.chunkCount.store(0u, std::memory_order_relaxed);
        slot.approxBytes.store(0u, std::memory_order_relaxed);
    }

    uint64_t RingFrameAllocator::AdvanceFrame() noexcept
    {
        const uint64_t nextEpoch = currentEpoch.load(std::memory_order_relaxed) + 1u;
        if (nextEpoch >= slotCount) {
            EndFrame(nextEpoch - slotCount);
        }
        currentEpoch.store(nextEpoch, std::memory_order_release);
        return nextEpoch;
    }

    uint64_t RingFrameAllocator::GetSlotChunkCount(uint64_t epoch) const noexcept
    {
        return slots[epoch % slotCount].chunkCount.load(std::memory_order_relaxed);
    }

    uint64_t RingFrameAllocator::GetSlotApproxBytes(uint64_t epoch) const noexcept
    {
        return slots[epoch % slotCount].approxBytes.load(std::memory_order_relaxed);
    }

} // namespace sky
