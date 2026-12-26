//
// Created on 2026/12/26.
//

#pragma once

// Jolt requires its configuration header before every other SDK header.
#include <Jolt/Jolt.h>

#include <Jolt/Core/TempAllocator.h>
#include <core/memory/Memory.h>
#include <core/memory/MemorySanitizer.h>
#include <core/platform/Platform.h>

#include <cstddef>
#include <cstdint>
#include <new>

namespace sky::phy {

    // Instance-owned 64 KiB chunk LIFO allocator for Jolt (non-TLS because Jolt hands off blocks across jobs).
    class SkyJoltTempAllocator final : public JPH::TempAllocator {
    public:
        static constexpr size_t kChunkBytes       = SKY_MEM_CHUNK_64K;
        static constexpr size_t kChunkHeaderBytes = 64u;
        static constexpr size_t kChunkUsableBytes = kChunkBytes - kChunkHeaderBytes;
        static constexpr size_t kAlignment        = static_cast<size_t>(JPH_RVECTOR_ALIGNMENT);

        static_assert((kAlignment & (kAlignment - 1u)) == 0u, "JPH_RVECTOR_ALIGNMENT must be a power of two");
        static_assert(kChunkHeaderBytes % kAlignment == 0u, "Chunk payload must preserve JPH_RVECTOR_ALIGNMENT");

        SkyJoltTempAllocator() noexcept = default;

        ~SkyJoltTempAllocator() noexcept override
        {
            while (oversizeHead != nullptr) {
                OversizeNode *prev = oversizeHead->prev;
                MemoryManager::Free(oversizeHead);
                oversizeHead = prev;
            }
            activeOversizeCount = 0u;

            if (activeChunk != nullptr) {
                if (activeChunk->next != nullptr) {
                    FreeChunkNode(activeChunk->next);
                    activeChunk->next = nullptr;
                }
                ChunkHeader *cur = activeChunk;
                while (cur != nullptr) {
                    ChunkHeader *prev = cur->prev;
                    FreeChunkNode(cur);
                    cur = prev;
                }
                activeChunk = nullptr;
            }
            currentUsage = 0u;
        }

        void *Allocate(JPH::uint inSize) override
        {
            if (inSize == 0u) {
                return nullptr;
            }

            const size_t rawSize = static_cast<size_t>(inSize);
            if (rawSize > SIZE_MAX - (kAlignment - 1u)) {
                return nullptr;
            }
            const size_t alignedSize = AlignUpSize(rawSize);

            if (alignedSize > kChunkUsableBytes) {
                return AllocateOversize(alignedSize);
            }

            if (activeChunk == nullptr) {
                activeChunk = AllocChunkNode();
                if (activeChunk == nullptr) {
                    return nullptr;
                }
            } else if (activeChunk->top + alignedSize > kChunkUsableBytes) {
                if (activeChunk->next != nullptr) {
                    activeChunk = activeChunk->next;
                } else {
                    ChunkHeader *nextChunk = AllocChunkNode();
                    if (nextChunk == nullptr) {
                        return nullptr;
                    }
                    nextChunk->prev   = activeChunk;
                    activeChunk->next = nextChunk;
                    activeChunk       = nextChunk;
                }
            }

            uint8_t *ptr = PayloadBase(activeChunk) + activeChunk->top;
            activeChunk->top += alignedSize;
            SKY_ASAN_UNPOISON(ptr, alignedSize);

            currentUsage += alignedSize;
            if (currentUsage > peakUsage) {
                peakUsage = currentUsage;
            }
            return ptr;
        }

        void Free(void *inAddress, JPH::uint inSize) override
        {
            if (inAddress == nullptr) {
                return;
            }

            const size_t rawSize     = static_cast<size_t>(inSize);
            const size_t alignedSize = rawSize <= SIZE_MAX - (kAlignment - 1u) ? AlignUpSize(rawSize) : 0u;

            if (oversizeHead != nullptr && OversizePayload(oversizeHead) == inAddress) {
                OversizeNode *node = oversizeHead;
                oversizeHead       = node->prev;
                --activeOversizeCount;
                currentUsage = currentUsage >= node->alignedSize ? (currentUsage - node->alignedSize) : 0u;
                MemoryManager::Free(node);
                return;
            }

            if (activeChunk != nullptr && activeChunk->top >= alignedSize) {
                uint8_t *expected = PayloadBase(activeChunk) + (activeChunk->top - alignedSize);
                if (expected == inAddress) {
                    activeChunk->top -= alignedSize;
                    currentUsage = currentUsage >= alignedSize ? (currentUsage - alignedSize) : 0u;
                    if (alignedSize > 0u) {
                        SKY_ASAN_POISON(expected, alignedSize);
                    }
                    if (activeChunk->top == 0u) {
                        if (activeChunk->prev != nullptr) {
                            // Retain the drained chunk as the single spare next chunk; release any older spare.
                            if (activeChunk->next != nullptr) {
                                FreeChunkNode(activeChunk->next);
                                activeChunk->next = nullptr;
                            }
                            activeChunk = activeChunk->prev;
                        } else if (activeChunk->next != nullptr) {
                            // Base chunk is now empty; retain only the 1 warm base chunk.
                            FreeChunkNode(activeChunk->next);
                            activeChunk->next = nullptr;
                        }
                    }
                    return;
                }
            }

            // Defensive fallback if an oversize block is freed out of strict LIFO order.
            for (OversizeNode **cur = &oversizeHead; *cur != nullptr; cur = &((*cur)->prev)) {
                if (OversizePayload(*cur) == inAddress) {
                    OversizeNode *node = *cur;
                    *cur               = node->prev;
                    --activeOversizeCount;
                    currentUsage = currentUsage >= node->alignedSize ? (currentUsage - node->alignedSize) : 0u;
                    MemoryManager::Free(node);
                    return;
                }
            }

            SKY_ASSERT(false && "SkyJoltTempAllocator::Free received invalid or out-of-order address");
        }

        void ReleaseUnusedChunks() noexcept
        {
            if (activeChunk == nullptr) {
                return;
            }
            if (activeChunk->next != nullptr) {
                FreeChunkNode(activeChunk->next);
                activeChunk->next = nullptr;
            }
            if (activeChunk->top == 0u && activeChunk->prev == nullptr) {
                FreeChunkNode(activeChunk);
                activeChunk = nullptr;
            }
        }

        size_t GetCurrentUsage() const noexcept
        {
            return currentUsage;
        }

        size_t GetPeakUsage() const noexcept
        {
            return peakUsage;
        }

        uint32_t GetRetainedChunkCount() const noexcept
        {
            return retainedChunkCount;
        }

        uint32_t GetActiveOversizeCount() const noexcept
        {
            return activeOversizeCount;
        }

        bool IsEmpty() const noexcept
        {
            return currentUsage == 0u && activeOversizeCount == 0u;
        }

    private:
        struct alignas(64) ChunkHeader {
            ChunkHeader *prev = nullptr;
            ChunkHeader *next = nullptr;
            size_t       top  = 0u;
        };

        struct alignas(64) OversizeNode {
            OversizeNode *prev        = nullptr;
            size_t        alignedSize = 0u;
        };

        static_assert(sizeof(ChunkHeader) == kChunkHeaderBytes, "ChunkHeader must occupy exactly kChunkHeaderBytes");
        static_assert(sizeof(OversizeNode) % kAlignment == 0u, "OversizeNode payload must preserve JPH_RVECTOR_ALIGNMENT");

        static constexpr size_t AlignUpSize(size_t size) noexcept
        {
            return (size + (kAlignment - 1u)) & ~(kAlignment - 1u);
        }

        static uint8_t *PayloadBase(ChunkHeader *chunk) noexcept
        {
            return reinterpret_cast<uint8_t *>(chunk) + kChunkHeaderBytes;
        }

        static void *OversizePayload(OversizeNode *node) noexcept
        {
            return reinterpret_cast<uint8_t *>(node) + sizeof(OversizeNode);
        }

        ChunkHeader *AllocChunkNode() noexcept
        {
            void *raw = MemoryManager::AllocChunk(kChunkBytes, MemoryTag::Physics);
            if (raw == nullptr) {
                return nullptr;
            }
            auto *chunk = new (raw) ChunkHeader();
            SKY_ASAN_POISON(PayloadBase(chunk), kChunkUsableBytes);
            ++retainedChunkCount;
            return chunk;
        }

        void FreeChunkNode(ChunkHeader *chunk) noexcept
        {
            if (chunk == nullptr) {
                return;
            }
            SKY_ASAN_UNPOISON(chunk, kChunkBytes);
            MemoryManager::FreeChunk(chunk, kChunkBytes, MemoryTag::Physics);
            if (retainedChunkCount > 0u) {
                --retainedChunkCount;
            }
        }

        void *AllocateOversize(size_t alignedSize) noexcept
        {
            constexpr size_t kOversizeAlign = (alignof(OversizeNode) > kAlignment) ? alignof(OversizeNode) : kAlignment;
            if (alignedSize > SIZE_MAX - sizeof(OversizeNode)) {
                return nullptr;
            }
            void *raw = MemoryManager::Alloc(sizeof(OversizeNode) + alignedSize, kOversizeAlign, MemoryTag::Physics);
            if (raw == nullptr) {
                return nullptr;
            }
            auto *node   = new (raw) OversizeNode{oversizeHead, alignedSize};
            oversizeHead = node;
            ++activeOversizeCount;

            currentUsage += alignedSize;
            if (currentUsage > peakUsage) {
                peakUsage = currentUsage;
            }
            return OversizePayload(node);
        }

        ChunkHeader  *activeChunk         = nullptr;
        OversizeNode *oversizeHead        = nullptr;
        size_t        currentUsage        = 0u;
        size_t        peakUsage           = 0u;
        uint32_t      retainedChunkCount  = 0u;
        uint32_t      activeOversizeCount = 0u;
    };

} // namespace sky::phy
