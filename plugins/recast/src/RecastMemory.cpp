//
// Created on 2026/12/26.
//

#include <recast/RecastMemory.h>

#include <core/memory/Memory.h>
#include <core/template/SpinLock.h>

#include <DetourAlloc.h>
#include <RecastAlloc.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

namespace sky::ai {

    namespace {
        void *RecastAlloc(size_t size, rcAllocHint /*hint*/)
        {
            return MemoryManager::Alloc(size, alignof(std::max_align_t), MemoryTag::Navigation);
        }

        void RecastFree(void *ptr)
        {
            MemoryManager::Free(ptr);
        }

        void *DetourAlloc(size_t size, dtAllocHint /*hint*/)
        {
            return MemoryManager::Alloc(size, alignof(std::max_align_t), MemoryTag::Navigation);
        }

        void DetourFree(void *ptr)
        {
            MemoryManager::Free(ptr);
        }

        // Per-image 3-state guard matching Recast/Detour static allocator globals in this link image.
        std::atomic<uint8_t> gRecastHooksState{0u};
    } // namespace

    void EnsureRecastMemoryHooksInstalled() noexcept
    {
        if (gRecastHooksState.load(std::memory_order_acquire) == 2u) {
            return;
        }
        uint8_t expected = 0u;
        if (gRecastHooksState.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {
            rcAllocSetCustom(&RecastAlloc, &RecastFree);
            dtAllocSetCustom(&DetourAlloc, &DetourFree);
            gRecastHooksState.store(2u, std::memory_order_release);
            return;
        }
        uint32_t spin = 0u;
        while (gRecastHooksState.load(std::memory_order_acquire) != 2u) {
            if (spin < 32u) {
                CpuPause();
                ++spin;
            } else {
                std::this_thread::yield();
            }
        }
    }

} // namespace sky::ai
