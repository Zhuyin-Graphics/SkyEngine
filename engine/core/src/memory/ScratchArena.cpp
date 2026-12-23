//
// Created on 2026/12/20.
//

#include <core/memory/ScratchArena.h>

#include <algorithm>
#include <cstdlib>
#if !SKY_USE_CUSTOM_MEMORY
    #include <atomic>
#endif

namespace sky {

    namespace {
#if SKY_USE_CUSTOM_MEMORY
        void DestroyThreadMemoryContext(void *raw)
        {
            auto *ctx = static_cast<ThreadMemoryContext *>(raw);
            if (ctx != nullptr) {
                ctx->~ThreadMemoryContext();
                MemoryManager::Free(ctx);
            }
        }
#else
        ThreadMemoryContext &GetFallbackThreadContext() noexcept
        {
            static std::atomic<uint32_t> nextFallbackSlot{1};
            thread_local ThreadMemoryContext tlsContext;
            if (tlsContext.threadSlotId == 0u) {
                tlsContext.threadSlotId = nextFallbackSlot.fetch_add(1u, std::memory_order_relaxed);
            }
            return tlsContext;
        }
#endif
    } // namespace

    void ScratchArena::ReturnChunk(ChunkHeader *chunk) noexcept
    {
        if (chunk == nullptr) {
            return;
        }
        SKY_ASAN_POISON(reinterpret_cast<uint8_t *>(chunk) + kChunkHeaderBytes, kChunkUsableBytes);
        if (spareChunk == nullptr) {
            chunk->prev = nullptr;
            spareChunk  = chunk;
            return;
        }
        SKY_ASAN_UNPOISON(chunk, kChunkBytes);
        MemoryManager::FreeChunk(chunk, kChunkBytes, MemoryTag::TempScratch);
    }

    void *ScratchArena::AllocateOversize(size_t size, size_t alignment) noexcept
    {
        const size_t effectiveAlign = std::max<size_t>(alignment, alignof(OversizeHeader));
        const size_t headerSpan     = Align(sizeof(OversizeHeader), effectiveAlign);
        const size_t payloadBytes   = std::max<size_t>(size, 1u);
        if (headerSpan < sizeof(OversizeHeader) || payloadBytes > SIZE_MAX - headerSpan) {
            return nullptr;
        }
        const size_t totalBytes = headerSpan + payloadBytes;

        void *raw = MemoryManager::Alloc(totalBytes, effectiveAlign, MemoryTag::TempScratch);
        if (raw == nullptr) {
            return nullptr;
        }
        auto *hdr    = new (raw) OversizeHeader();
        hdr->prev    = oversizeHead;
        hdr->bytes   = size;
        oversizeHead = hdr;

        usedBytes += size;
        if (usedBytes > peakBytes) {
            peakBytes = usedBytes;
        }
        return static_cast<uint8_t *>(raw) + headerSpan;
    }

    void *ScratchArena::AllocateSlow(size_t size, size_t alignment) noexcept
    {
        if (size > kChunkUsableBytes || alignment > kChunkHeaderBytes) {
            return AllocateOversize(size, alignment);
        }

        ChunkHeader *chunk = nullptr;
        if (spareChunk != nullptr) {
            chunk      = spareChunk;
            spareChunk = nullptr;
        } else {
            void *raw = MemoryManager::AllocChunk(kChunkBytes, MemoryTag::TempScratch);
            if (raw == nullptr) {
                return nullptr;
            }
            chunk           = new (raw) ChunkHeader();
            chunk->capacity = static_cast<uint32_t>(kChunkUsableBytes);
            SKY_ASAN_POISON(static_cast<uint8_t *>(raw) + kChunkHeaderBytes, kChunkUsableBytes);
        }

        chunk->prev = activeChunk;
        activeChunk = chunk;
        ++activeChunkCount;

        uint8_t *base = reinterpret_cast<uint8_t *>(chunk) + kChunkHeaderBytes;
        cur           = base + size;
        end           = base + kChunkUsableBytes;
        usedBytes += size;
        if (usedBytes > peakBytes) {
            peakBytes = usedBytes;
        }
        if (size > 0u) {
            SKY_ASAN_UNPOISON(base, size);
        }
        return base;
    }

    void ScratchArena::Rewind(const Mark &mark) noexcept
    {
        while (oversizeHead != mark.oversize && oversizeHead != nullptr) {
            OversizeHeader *prev = oversizeHead->prev;
            MemoryManager::Free(oversizeHead);
            oversizeHead = prev;
        }

        bool poppedChunk = false;
        while (activeChunk != mark.chunk && activeChunk != nullptr) {
            ChunkHeader *prev = activeChunk->prev;
            ReturnChunk(activeChunk);
            activeChunk = prev;
            poppedChunk = true;
            if (activeChunkCount > 0u) {
                --activeChunkCount;
            }
        }

        if (activeChunk != nullptr) {
            uint8_t *base      = reinterpret_cast<uint8_t *>(activeChunk) + kChunkHeaderBytes;
            uint8_t *chunkEnd  = base + kChunkUsableBytes;
            uint8_t *targetCur = mark.cur != nullptr ? mark.cur : base;
            // After popping spilled chunks, cur still pointed into a different chunk; poison to this chunk's end.
            uint8_t *poisonEnd = poppedChunk ? chunkEnd : cur;
            if (poisonEnd != nullptr && poisonEnd > targetCur) {
                SKY_ASAN_POISON(targetCur, static_cast<size_t>(poisonEnd - targetCur));
            }
            cur = targetCur;
            end = chunkEnd;
        } else {
            cur = nullptr;
            end = nullptr;
        }
        usedBytes = mark.usedBytes;
    }

    void ScratchArena::Reset() noexcept
    {
        Rewind(Mark{});
        peakBytes = 0;
    }

    void ScratchArena::ReleaseSpare() noexcept
    {
        if (spareChunk != nullptr) {
            SKY_ASAN_UNPOISON(spareChunk, kChunkBytes);
            MemoryManager::FreeChunk(spareChunk, kChunkBytes, MemoryTag::TempScratch);
            spareChunk = nullptr;
        }
    }

    void ScratchArena::ReleaseAll() noexcept
    {
        Reset();
        ReleaseSpare();
    }

    ThreadMemoryContext &ThreadMemoryContext::Current() noexcept
    {
#if SKY_USE_CUSTOM_MEMORY
        auto *ctx = static_cast<ThreadMemoryContext *>(SkyMem_GetThreadUserData());
        if (ctx != nullptr) [[likely]] {
            return *ctx;
        }

        void *raw = MemoryManager::Alloc(sizeof(ThreadMemoryContext), alignof(ThreadMemoryContext), MemoryTag::Core);
        if (raw == nullptr) [[unlikely]] {
            SKY_UNEXPECTED;
            std::abort();
        }
        ctx               = new (raw) ThreadMemoryContext();
        ctx->threadSlotId = SkyMem_GetThreadSlotId();
        SkyMem_SetThreadUserData(ctx, &DestroyThreadMemoryContext);
        return *ctx;
#else
        return GetFallbackThreadContext();
#endif
    }

    void ThreadMemoryContext::FlushCurrentThread() noexcept
    {
#if SKY_USE_CUSTOM_MEMORY
        auto *ctx = static_cast<ThreadMemoryContext *>(SkyMem_GetThreadUserData());
        if (ctx != nullptr) {
            for (auto &bank : ctx->scratchBanks) {
                bank.ReleaseSpare();
            }
        }
        SkyMem_FlushCurrentThread();
#else
        auto &ctx = GetFallbackThreadContext();
        for (auto &bank : ctx.scratchBanks) {
            bank.ReleaseSpare();
        }
#endif
    }

    ScratchScope AcquireScratch(const ScratchArena *conflict) noexcept
    {
        auto &ctx = ThreadMemoryContext::Current();
        if (conflict == &ctx.scratchBanks[0]) {
            return ScratchScope(ctx.scratchBanks[1]);
        }
        return ScratchScope(ctx.scratchBanks[0]);
    }

} // namespace sky
