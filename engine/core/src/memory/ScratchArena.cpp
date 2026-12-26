//
// Created on 2026/12/20.
//

#include <core/memory/ScratchArena.h>

#include <algorithm>
#include <cstdlib>
#if !SKY_USE_CUSTOM_MEMORY
    #include <core/environment/Singleton.h>
    #include <core/template/SpinLock.h>

    #include <atomic>
    #include <thread>
#endif

namespace sky {

#if !SKY_USE_CUSTOM_MEMORY
    namespace detail {
        class FallbackThreadRegistry;
        // Cached pointer avoids acquiring Environment::mutex from worker startup or thread exit.
        std::atomic<FallbackThreadRegistry *> gCachedFallbackRegistry{nullptr};

        // Cross-DLL singleton mirroring SkyMemory's 3-state thread-detach hook registry when custom memory is OFF.
        class FallbackThreadRegistry : public Singleton<FallbackThreadRegistry> {
            friend class Singleton<FallbackThreadRegistry>;

        public:
            static constexpr uint32_t kMaxDetachHooks = 128u;
            static constexpr uint32_t kHookFree       = 0u;
            static constexpr uint32_t kHookActive     = 1u;
            static constexpr uint32_t kHookDraining   = 2u;

            ~FallbackThreadRegistry() override
            {
                FallbackThreadRegistry *expected = this;
                gCachedFallbackRegistry.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            }

            uint32_t AllocateSlotId() noexcept
            {
                uint32_t slotId = 0u;
                do {
                    slotId = nextThreadSlot.fetch_add(1u, std::memory_order_relaxed);
                } while (slotId == 0u);
                return slotId;
            }

            uint32_t RegisterDetachHook(SkyMemThreadDetachFn fn, void *userData) noexcept
            {
                if (fn == nullptr) {
                    return 0u;
                }
                hookLock.lock();
                for (uint32_t i = 0u; i < kMaxDetachHooks; ++i) {
                    auto &hook = detachHooks[i];
                    if (hook.state.load(std::memory_order_relaxed) == kHookFree) {
                        hook.fn       = fn;
                        hook.userData = userData;
                        hook.state.store(kHookActive, std::memory_order_release);
                        hookLock.unlock();
                        return i + 1u;
                    }
                }
                hookLock.unlock();
                return 0u;
            }

            void UnregisterDetachHook(uint32_t hookId) noexcept
            {
                if (hookId == 0u || hookId > kMaxDetachHooks) {
                    return;
                }
                hookLock.lock();
                auto &hook = detachHooks[hookId - 1u];
                if (hook.state.load(std::memory_order_relaxed) != kHookActive) {
                    hookLock.unlock();
                    return;
                }
                hook.state.store(kHookDraining, std::memory_order_release);
                hook.fn       = nullptr;
                hook.userData = nullptr;
                hookLock.unlock();

                uint32_t spin = 0u;
                while (hook.inFlight.load(std::memory_order_acquire) != 0u) {
                    if (spin < 32u) {
                        CpuPause();
                        ++spin;
                    } else {
                        std::this_thread::yield();
                    }
                }

                hookLock.lock();
                hook.state.store(kHookFree, std::memory_order_release);
                hookLock.unlock();
            }

            void NotifyDetachHooks() noexcept
            {
                for (uint32_t i = 0u; i < kMaxDetachHooks; ++i) {
                    auto &hook = detachHooks[i];
                    if (hook.state.load(std::memory_order_acquire) != kHookActive) {
                        continue;
                    }
                    SkyMemThreadDetachFn fn = nullptr;
                    void                *ud = nullptr;
                    hookLock.lock();
                    if (hook.state.load(std::memory_order_relaxed) == kHookActive && hook.fn != nullptr) {
                        fn = hook.fn;
                        ud = hook.userData;
                        hook.inFlight.fetch_add(1u, std::memory_order_acq_rel);
                    }
                    hookLock.unlock();
                    if (fn != nullptr) {
                        fn(ud);
                        hook.inFlight.fetch_sub(1u, std::memory_order_release);
                    }
                }
            }

        private:
            struct DetachHook {
                std::atomic<uint32_t> state{kHookFree};
                std::atomic<uint32_t> inFlight{0u};
                SkyMemThreadDetachFn  fn       = nullptr;
                void                 *userData = nullptr;
            };

            FallbackThreadRegistry() = default;

            std::atomic<uint32_t> nextThreadSlot{1u};
            SpinLock              hookLock;
            DetachHook            detachHooks[kMaxDetachHooks]{};
        };

        FallbackThreadRegistry *GetFallbackRegistry() noexcept
        {
            if (auto *cached = gCachedFallbackRegistry.load(std::memory_order_acquire); cached != nullptr) [[likely]] {
                return cached;
            }
            auto *registry = FallbackThreadRegistry::Get();
            if (registry != nullptr) {
                gCachedFallbackRegistry.store(registry, std::memory_order_release);
            }
            return registry;
        }

        FallbackThreadRegistry *TryGetFallbackRegistry() noexcept
        {
            return gCachedFallbackRegistry.load(std::memory_order_acquire);
        }

        // Trivial TLS copy stays readable while ~ThreadMemoryContext() runs detach hooks.
        thread_local uint32_t gFallbackThreadSlotId = 0u;
    } // namespace detail
#endif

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
            thread_local ThreadMemoryContext tlsContext;
            if (tlsContext.threadSlotId == 0u) {
                const uint32_t slotId         = detail::GetFallbackRegistry()->AllocateSlotId();
                tlsContext.threadSlotId       = slotId;
                detail::gFallbackThreadSlotId = slotId;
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

#if SKY_USE_CUSTOM_MEMORY
    ThreadMemoryContext::~ThreadMemoryContext() noexcept = default;
#else
    ThreadMemoryContext::~ThreadMemoryContext() noexcept
    {
        if (threadSlotId != 0u) {
            detail::gFallbackThreadSlotId = threadSlotId;
            if (auto *registry = detail::TryGetFallbackRegistry(); registry != nullptr) {
                registry->NotifyDetachHooks();
            }
            detail::gFallbackThreadSlotId = 0u;
        }
    }

    namespace detail {
        uint32_t GetCurrentThreadSlotId() noexcept
        {
            if (gFallbackThreadSlotId != 0u) [[likely]] {
                return gFallbackThreadSlotId;
            }
            return ThreadMemoryContext::Current().threadSlotId;
        }

        uint32_t RegisterThreadDetachHook(SkyMemThreadDetachFn fn, void *userData) noexcept
        {
            return GetFallbackRegistry()->RegisterDetachHook(fn, userData);
        }

        void UnregisterThreadDetachHook(uint32_t hookId) noexcept
        {
            if (hookId == 0u) {
                return;
            }
            auto *registry = TryGetFallbackRegistry();
            if (registry == nullptr) {
                registry = FallbackThreadRegistry::TryGet();
                if (registry != nullptr) {
                    gCachedFallbackRegistry.store(registry, std::memory_order_release);
                }
            }
            if (registry != nullptr) {
                registry->UnregisterDetachHook(hookId);
            }
        }
    } // namespace detail
#endif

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
        if (detail::gFallbackThreadSlotId != 0u) {
            auto &ctx = GetFallbackThreadContext();
            for (auto &bank : ctx.scratchBanks) {
                bank.ReleaseSpare();
            }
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
