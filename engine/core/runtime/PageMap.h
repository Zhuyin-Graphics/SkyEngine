//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/VirtualMemory.h>
#include <core/platform/Platform.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstdint>

namespace sky::detail {

    // PageMap leaf lower 2 bits classify every 64 KiB chunk owned by SlabHeap.
    enum class PageKind : uint64_t {
        Invalid    = 0,
        SmallChunk = 1, // Upper 62 bits = SmallChunkDesc* (4 x 16 KiB spans)
        MediumSpan = 2, // Upper 62 bits = SpanHeader* (1 x 64 KiB span, out-of-line header)
        LargeAlloc = 3, // Upper 62 bits = LargeAllocDesc* (VirtualMemory allocation)
    };

    inline constexpr uint64_t kPageKindMask = 3ULL;

    inline uint64_t PackPageEntry(PageKind kind, void *desc) noexcept
    {
        return (reinterpret_cast<uintptr_t>(desc) & ~kPageKindMask) | static_cast<uint64_t>(kind);
    }

    inline PageKind UnpackPageKind(uint64_t entry) noexcept
    {
        return static_cast<PageKind>(entry & kPageKindMask);
    }

    inline void *UnpackPageDesc(uint64_t entry) noexcept
    {
        return reinterpret_cast<void *>(static_cast<uintptr_t>(entry & ~kPageKindMask));
    }

    // Lock-free reader 3-level radix tree (+ 9-bit LA57 root) indexed by 64 KiB chunk address.
    // Allocates internal nodes exclusively from VirtualMemory so it never recurses into operator new.
    class PageMap {
    public:
        static constexpr uint32_t kChunkShift = 16; // 64 KiB chunk granularity
        static constexpr uint32_t kL2Bits     = 10; // 1024 entries = 8 KiB
        static constexpr uint32_t kL1Bits     = 11; // 2048 entries = 16 KiB
        static constexpr uint32_t kL0Bits     = 11; // 2048 entries = 16 KiB
        static constexpr uint32_t kTopBits    = 9;  // 512 roots for 57-bit VA support

        static constexpr size_t kL2Size  = 1u << kL2Bits;
        static constexpr size_t kL1Size  = 1u << kL1Bits;
        static constexpr size_t kL0Size  = 1u << kL0Bits;
        static constexpr size_t kTopSize = 1u << kTopBits;

        static uint64_t NormalizeAddress(const void *ptr) noexcept
        {
            uint64_t addr = reinterpret_cast<uintptr_t>(ptr);
#if defined(SKY_PLATFORM_ARCH_ARM64)
            // Strip ARM64 Top-Byte Ignore (TBI / MTE / Scudo tag) bits 56..63.
            addr &= 0x00FFFFFFFFFFFFFFULL;
#endif
            return addr;
        }

        uint64_t Get(const void *ptr) const noexcept
        {
            if (ptr == nullptr) {
                return 0;
            }
            const uint64_t addr   = NormalizeAddress(ptr);
            const uint64_t topIdx = (addr >> 48) & (kTopSize - 1);
            const auto    *l0     = roots[topIdx].load(std::memory_order_acquire);
            if (l0 == nullptr) {
                return 0;
            }
            const uint64_t l0Idx = (addr >> (kChunkShift + kL2Bits + kL1Bits)) & (kL0Size - 1);
            const auto    *l1    = l0->children[l0Idx].load(std::memory_order_acquire);
            if (l1 == nullptr) {
                return 0;
            }
            const uint64_t l1Idx = (addr >> (kChunkShift + kL2Bits)) & (kL1Size - 1);
            const auto    *l2    = l1->children[l1Idx].load(std::memory_order_acquire);
            if (l2 == nullptr) {
                return 0;
            }
            const uint64_t l2Idx = (addr >> kChunkShift) & (kL2Size - 1);
            return l2->entries[l2Idx].load(std::memory_order_acquire);
        }

        bool Set(const void *ptr, uint64_t entry) noexcept
        {
            if (ptr == nullptr) {
                return false;
            }
            const uint64_t addr   = NormalizeAddress(ptr);
            const uint64_t topIdx = (addr >> 48) & (kTopSize - 1);
            L0Node        *l0     = roots[topIdx].load(std::memory_order_acquire);
            if (l0 == nullptr) {
                l0 = EnsureL0(topIdx);
                if (l0 == nullptr) {
                    return false;
                }
            }

            const uint64_t l0Idx = (addr >> (kChunkShift + kL2Bits + kL1Bits)) & (kL0Size - 1);
            L1Node        *l1    = l0->children[l0Idx].load(std::memory_order_acquire);
            if (l1 == nullptr) {
                l1 = EnsureL1(l0, l0Idx);
                if (l1 == nullptr) {
                    return false;
                }
            }

            const uint64_t l1Idx = (addr >> (kChunkShift + kL2Bits)) & (kL1Size - 1);
            L2Node        *l2    = l1->children[l1Idx].load(std::memory_order_acquire);
            if (l2 == nullptr) {
                l2 = EnsureL2(l1, l1Idx);
                if (l2 == nullptr) {
                    return false;
                }
            }

            const uint64_t l2Idx = (addr >> kChunkShift) & (kL2Size - 1);
            l2->entries[l2Idx].store(entry, std::memory_order_release);
            return true;
        }

        void Clear(const void *ptr) noexcept
        {
            if (ptr == nullptr) {
                return;
            }
            const uint64_t addr   = NormalizeAddress(ptr);
            const uint64_t topIdx = (addr >> 48) & (kTopSize - 1);
            auto          *l0     = roots[topIdx].load(std::memory_order_acquire);
            if (l0 == nullptr) {
                return;
            }
            const uint64_t l0Idx = (addr >> (kChunkShift + kL2Bits + kL1Bits)) & (kL0Size - 1);
            auto          *l1    = l0->children[l0Idx].load(std::memory_order_acquire);
            if (l1 == nullptr) {
                return;
            }
            const uint64_t l1Idx = (addr >> (kChunkShift + kL2Bits)) & (kL1Size - 1);
            auto          *l2    = l1->children[l1Idx].load(std::memory_order_acquire);
            if (l2 == nullptr) {
                return;
            }
            const uint64_t l2Idx = (addr >> kChunkShift) & (kL2Size - 1);
            l2->entries[l2Idx].store(0, std::memory_order_release);
        }

    private:
        struct L2Node {
            std::atomic<uint64_t> entries[kL2Size];
        };
        struct L1Node {
            std::atomic<L2Node *> children[kL1Size];
        };
        struct L0Node {
            std::atomic<L1Node *> children[kL0Size];
        };

        template <typename NodeT>
        NodeT *AllocNodeLocked() noexcept
        {
            const size_t bytes = sizeof(NodeT);
            if (metaCur + bytes > metaEnd) {
                constexpr size_t kMetaBlockBytes = 256 * 1024;
                void            *mem             = VirtualMemory::Reserve(kMetaBlockBytes, 65536);
                if (mem == nullptr || !VirtualMemory::Commit(mem, kMetaBlockBytes, PageAccess::READ_WRITE)) {
                    if (mem != nullptr) {
                        VirtualMemory::Release(mem, kMetaBlockBytes);
                    }
                    return nullptr;
                }
                metaCur = static_cast<uint8_t *>(mem);
                metaEnd = metaCur + kMetaBlockBytes;
            }
            auto *node = reinterpret_cast<NodeT *>(metaCur);
            metaCur += bytes;
            return node;
        }

        L0Node *EnsureL0(uint64_t topIdx) noexcept
        {
            nodeLock.lock();
            L0Node *node = roots[topIdx].load(std::memory_order_relaxed);
            if (node == nullptr) {
                node = AllocNodeLocked<L0Node>();
                if (node != nullptr) {
                    roots[topIdx].store(node, std::memory_order_release);
                }
            }
            nodeLock.unlock();
            return node;
        }

        L1Node *EnsureL1(L0Node *l0, uint64_t l0Idx) noexcept
        {
            nodeLock.lock();
            L1Node *node = l0->children[l0Idx].load(std::memory_order_relaxed);
            if (node == nullptr) {
                node = AllocNodeLocked<L1Node>();
                if (node != nullptr) {
                    l0->children[l0Idx].store(node, std::memory_order_release);
                }
            }
            nodeLock.unlock();
            return node;
        }

        L2Node *EnsureL2(L1Node *l1, uint64_t l1Idx) noexcept
        {
            nodeLock.lock();
            L2Node *node = l1->children[l1Idx].load(std::memory_order_relaxed);
            if (node == nullptr) {
                node = AllocNodeLocked<L2Node>();
                if (node != nullptr) {
                    l1->children[l1Idx].store(node, std::memory_order_release);
                }
            }
            nodeLock.unlock();
            return node;
        }

        std::atomic<L0Node *> roots[kTopSize]{};
        SpinLock              nodeLock;
        uint8_t              *metaCur = nullptr;
        uint8_t              *metaEnd = nullptr;
    };

} // namespace sky::detail
