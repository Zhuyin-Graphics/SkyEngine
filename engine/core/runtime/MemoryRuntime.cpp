//
// Created on 2026/12/20.
//

#include <core/memory/MemoryRuntime.h>
#include "SlabHeap.h"

#include <core/memory/VirtualMemory.h>
#include <core/platform/BuildConfig.h>
#include <core/platform/Platform.h>
#include <core/template/SpinLock.h>
#include <core/util/Memory.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if defined(SKY_PLATFORM_WINDOWS)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <pthread.h>
#endif

#ifdef TRACY_ENABLE
    #include <tracy/Tracy.hpp>
#endif

namespace sky::detail {

    namespace {
        constexpr uint32_t kMaxNameLen        = 64;
        constexpr uint32_t kMaxDetachHooks    = 128;
        constexpr uint32_t kMaxReclaimHooks   = 64;
        constexpr uint32_t kHookFree          = 0u;
        constexpr uint32_t kHookActive        = 1u;
        constexpr uint32_t kHookDraining      = 2u;

        struct NameSlot {
            char name[kMaxNameLen]{};
        };

        struct DetachHook {
            std::atomic<uint32_t> state{kHookFree};
            std::atomic<uint32_t> inFlight{0};
            SkyMemThreadDetachFn  fn       = nullptr;
            void                 *userData = nullptr;
        };

        struct ReclaimHook {
            std::atomic<uint32_t> state{kHookFree};
            std::atomic<uint32_t> inFlight{0};
            SkyMemReclaimFn       fn       = nullptr;
            void                 *userData = nullptr;
        };

        void WaitHookInFlight(const std::atomic<uint32_t> &inFlight) noexcept
        {
            uint32_t spin = 0u;
            while (inFlight.load(std::memory_order_acquire) != 0u) {
                if (spin < 32u) {
                    sky::CpuPause();
                    ++spin;
                } else {
                    std::this_thread::yield();
                }
            }
        }

        // Zero-initialized process-wide state ready before any C++ static constructor runs.
        struct RuntimeState {
            SlabHeap heap;

            SpinLock              registryLock;
            uint32_t              moduleCount = 0;
            NameSlot              moduleNames[SKY_MEM_MAX_MODULES]{};
            uint32_t              tagCount = 0;
            NameSlot              tagNames[SKY_MEM_MAX_TAGS]{};

            SpinLock              shardLock;
            ThreadStatShard      *allShardsHead  = nullptr;
            uint8_t              *shardBumpCur   = nullptr;
            uint8_t              *shardBumpEnd   = nullptr;

            SpinLock              tlsPoolLock;
            ThreadHeapState      *freeTlsHead    = nullptr;
            uint8_t              *tlsBumpCur     = nullptr;
            uint8_t              *tlsBumpEnd     = nullptr;

            // Cumulative deltas from exited threads + folded peaks.
            SpinLock              foldLock;
            BucketDelta           retiredModules[SKY_MEM_MAX_MODULES]{};
            BucketDelta           retiredTags[SKY_MEM_MAX_TAGS]{};
            SkyMemBucketStats     foldedModules[SKY_MEM_MAX_MODULES]{};
            SkyMemBucketStats     foldedTags[SKY_MEM_MAX_TAGS]{};
            SkyMemGlobalStats     foldedGlobal{};

            std::atomic<uint32_t> nextThreadSlot{1};

            SpinLock              hookLock;
            DetachHook            detachHooks[kMaxDetachHooks]{};
            ReclaimHook           reclaimHooks[kMaxReclaimHooks]{};

#if !defined(SKY_PLATFORM_WINDOWS)
            pthread_key_t         posixTlsKey{};
            std::atomic<uint32_t> posixTlsKeyReady{0};
            SpinLock              posixTlsKeyLock;
#else
            DWORD                 winFlsIndex = FLS_OUT_OF_INDEXES;
            std::atomic<uint32_t> winFlsReady{0};
            SpinLock              winFlsLock;
#endif
        };

        RuntimeState gRuntime;

        void CopyFixedName(char *dst, size_t dstCap, const char *src) noexcept
        {
            if (dst == nullptr || dstCap == 0u) {
                return;
            }
            if (src == nullptr) {
                dst[0] = '\0';
                return;
            }
            const size_t len = std::min(std::strlen(src), dstCap - 1u);
            if (len > 0u) {
                std::memcpy(dst, src, len);
            }
            dst[len] = '\0';
        }

        void EnsureBuiltinNamesLocked() noexcept
        {
            if (gRuntime.moduleCount == 0u) {
                CopyFixedName(gRuntime.moduleNames[0].name, kMaxNameLen, "Unknown");
                gRuntime.moduleCount = 1u;
            }
            if (gRuntime.tagCount == 0u) {
                static constexpr const char *kBuiltinTags[] = {
                    "Default",     "Core",       "Async",       "ECS",       "NameTable",
                    "Reflection",  "Asset",      "AuroraRHI",   "AuroraRDG", "AuroraScene",
                    "Animation",   "Particle",   "Physics",     "Navigation","Audio",
                    "Network",     "Terrain",    "Vegetation",  "Editor",    "Script",
                    "TempScratch", "FrameArena", "ThirdParty"
                };
                constexpr uint32_t kBuiltinCount = static_cast<uint32_t>(sizeof(kBuiltinTags) / sizeof(kBuiltinTags[0]));
                for (uint32_t i = 0; i < kBuiltinCount; ++i) {
                    CopyFixedName(gRuntime.tagNames[i].name, kMaxNameLen, kBuiltinTags[i]);
                }
                gRuntime.tagCount = kBuiltinCount;
            }
        }

        ThreadStatShard *AcquireStatShard() noexcept
        {
            gRuntime.shardLock.lock();
            // Scan existing shards for an inactive one before allocating new pages.
            for (ThreadStatShard *cur = gRuntime.allShardsHead; cur != nullptr; cur = cur->next) {
                uint32_t expected = 0u;
                if (cur->active.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
                    gRuntime.shardLock.unlock();
                    return cur;
                }
            }

            const size_t stride = Align(sizeof(ThreadStatShard), alignof(ThreadStatShard));
            if (gRuntime.shardBumpCur + stride > gRuntime.shardBumpEnd) {
                constexpr size_t kBlockBytes = 256 * 1024;
                void            *mem         = VirtualMemory::Reserve(kBlockBytes, 65536);
                if (mem == nullptr || !VirtualMemory::Commit(mem, kBlockBytes, PageAccess::READ_WRITE)) {
                    if (mem != nullptr) {
                        VirtualMemory::Release(mem, kBlockBytes);
                    }
                    gRuntime.shardLock.unlock();
                    return nullptr;
                }
                gRuntime.shardBumpCur = static_cast<uint8_t *>(mem);
                gRuntime.shardBumpEnd = gRuntime.shardBumpCur + kBlockBytes;
            }
            auto *shard = reinterpret_cast<ThreadStatShard *>(gRuntime.shardBumpCur);
            gRuntime.shardBumpCur += stride;
            std::memset(shard, 0, sizeof(ThreadStatShard));
            shard->active.store(1u, std::memory_order_relaxed);
            shard->next            = gRuntime.allShardsHead;
            gRuntime.allShardsHead = shard;
            gRuntime.shardLock.unlock();
            return shard;
        }

        void RetireStatShard(ThreadStatShard *shard) noexcept
        {
            if (shard == nullptr) {
                return;
            }
            gRuntime.foldLock.lock();
            for (uint32_t i = 0; i < SKY_MEM_MAX_MODULES; ++i) {
                gRuntime.retiredModules[i].liveBytesDelta += shard->modules[i].liveBytesDelta;
                gRuntime.retiredModules[i].allocCount += shard->modules[i].allocCount;
                gRuntime.retiredModules[i].freeCount += shard->modules[i].freeCount;
                shard->modules[i] = {};
            }
            for (uint32_t i = 0; i < SKY_MEM_MAX_TAGS; ++i) {
                gRuntime.retiredTags[i].liveBytesDelta += shard->tags[i].liveBytesDelta;
                gRuntime.retiredTags[i].allocCount += shard->tags[i].allocCount;
                gRuntime.retiredTags[i].freeCount += shard->tags[i].freeCount;
                shard->tags[i] = {};
            }
            gRuntime.foldLock.unlock();
            shard->active.store(0u, std::memory_order_release);
        }

        void CleanupThreadState(ThreadHeapState *tls) noexcept
        {
            if (tls == nullptr) {
                return;
            }
            // Run registered L2 detach hooks before tearing down thread userData and L1 slab cache.
            for (uint32_t i = 0; i < kMaxDetachHooks; ++i) {
                auto &hook = gRuntime.detachHooks[i];
                if (hook.state.load(std::memory_order_acquire) != kHookActive) {
                    continue;
                }
                SkyMemThreadDetachFn fn = nullptr;
                void                *ud = nullptr;
                gRuntime.hookLock.lock();
                if (hook.state.load(std::memory_order_relaxed) == kHookActive && hook.fn != nullptr) {
                    fn = hook.fn;
                    ud = hook.userData;
                    hook.inFlight.fetch_add(1u, std::memory_order_acq_rel);
                }
                gRuntime.hookLock.unlock();
                if (fn != nullptr) {
                    fn(ud);
                    hook.inFlight.fetch_sub(1u, std::memory_order_release);
                }
            }

            if (tls->userData != nullptr) {
                void                *ud   = tls->userData;
                SkyMemThreadDetachFn dtor = tls->userDataDestructor;
                tls->userData             = nullptr;
                tls->userDataDestructor   = nullptr;
                if (dtor != nullptr) {
                    dtor(ud);
                }
            }

            gRuntime.heap.FlushThreadCache(*tls);
            RetireStatShard(tls->statShard);
            tls->statShard = nullptr;

            // Recycle ThreadHeapState without OS syscalls (safe under Win32 DllMain loader lock).
            gRuntime.tlsPoolLock.lock();
            *reinterpret_cast<ThreadHeapState **>(tls) = gRuntime.freeTlsHead;
            gRuntime.freeTlsHead                       = tls;
            gRuntime.tlsPoolLock.unlock();
        }

#if !defined(SKY_PLATFORM_WINDOWS)
        void PosixTlsDestructor(void *raw)
        {
            if (raw == nullptr) {
                return;
            }
            // Keep exiting thread's ThreadHeapState bound while detach hooks flush pools/contexts.
            ::pthread_setspecific(gRuntime.posixTlsKey, raw);
            CleanupThreadState(static_cast<ThreadHeapState *>(raw));
            ::pthread_setspecific(gRuntime.posixTlsKey, nullptr);
        }

        void EnsurePosixTlsKey() noexcept
        {
            if (gRuntime.posixTlsKeyReady.load(std::memory_order_acquire) != 0u) [[likely]] {
                return;
            }
            gRuntime.posixTlsKeyLock.lock();
            if (gRuntime.posixTlsKeyReady.load(std::memory_order_relaxed) == 0u) {
                ::pthread_key_create(&gRuntime.posixTlsKey, &PosixTlsDestructor);
                gRuntime.posixTlsKeyReady.store(1u, std::memory_order_release);
            }
            gRuntime.posixTlsKeyLock.unlock();
        }
#else
        VOID WINAPI WinFlsDestructor(PVOID raw)
        {
            if (raw == nullptr) {
                return;
            }
            // Runs outside Win32 Loader Lock in both SHARED and STATIC packaging modes.
            ::FlsSetValue(gRuntime.winFlsIndex, raw);
            CleanupThreadState(static_cast<ThreadHeapState *>(raw));
            ::FlsSetValue(gRuntime.winFlsIndex, nullptr);
        }

        void EnsureWinFls() noexcept
        {
            if (gRuntime.winFlsReady.load(std::memory_order_acquire) != 0u) [[likely]] {
                return;
            }
            gRuntime.winFlsLock.lock();
            if (gRuntime.winFlsReady.load(std::memory_order_relaxed) == 0u) {
                gRuntime.winFlsIndex = ::FlsAlloc(&WinFlsDestructor);
                gRuntime.winFlsReady.store(1u, std::memory_order_release);
            }
            gRuntime.winFlsLock.unlock();
        }
#endif

        ThreadHeapState *AllocThreadHeapState() noexcept
        {
            ThreadHeapState *tls = nullptr;
            gRuntime.tlsPoolLock.lock();
            if (gRuntime.freeTlsHead != nullptr) {
                tls                  = gRuntime.freeTlsHead;
                gRuntime.freeTlsHead = *reinterpret_cast<ThreadHeapState **>(tls);
            } else {
                const size_t stride = Align(sizeof(ThreadHeapState), alignof(ThreadHeapState));
                if (gRuntime.tlsBumpCur + stride > gRuntime.tlsBumpEnd) {
                    constexpr size_t kBlockBytes = 65536;
                    void            *mem         = VirtualMemory::Reserve(kBlockBytes, 65536);
                    if (mem != nullptr && VirtualMemory::Commit(mem, kBlockBytes, PageAccess::READ_WRITE)) {
                        gRuntime.tlsBumpCur = static_cast<uint8_t *>(mem);
                        gRuntime.tlsBumpEnd = gRuntime.tlsBumpCur + kBlockBytes;
                    } else if (mem != nullptr) {
                        VirtualMemory::Release(mem, kBlockBytes);
                    }
                }
                if (gRuntime.tlsBumpCur + stride <= gRuntime.tlsBumpEnd) {
                    tls = reinterpret_cast<ThreadHeapState *>(gRuntime.tlsBumpCur);
                    gRuntime.tlsBumpCur += stride;
                }
            }
            gRuntime.tlsPoolLock.unlock();

            if (tls == nullptr) {
                return nullptr;
            }
            std::memset(tls, 0, sizeof(ThreadHeapState));
            uint32_t slotId = 0u;
            do {
                slotId = gRuntime.nextThreadSlot.fetch_add(1u, std::memory_order_relaxed);
            } while (slotId == 0u);
            tls->slotId    = slotId;
            tls->statShard = AcquireStatShard();
            return tls;
        }

        ThreadHeapState &GetThreadState() noexcept
        {
            // Fast path via OS TLS slot (avoids dynamic-TLS __tls_get_addr issues in dlopen modules).
#if defined(SKY_PLATFORM_WINDOWS)
            EnsureWinFls();
            auto *tls = static_cast<ThreadHeapState *>(::FlsGetValue(gRuntime.winFlsIndex));
            if (tls == nullptr) [[unlikely]] {
                tls = AllocThreadHeapState();
                ::FlsSetValue(gRuntime.winFlsIndex, tls);
            }
            return *tls;
#else
            EnsurePosixTlsKey();
            auto *tls = static_cast<ThreadHeapState *>(::pthread_getspecific(gRuntime.posixTlsKey));
            if (tls == nullptr) [[unlikely]] {
                tls = AllocThreadHeapState();
                ::pthread_setspecific(gRuntime.posixTlsKey, tls);
            }
            return *tls;
#endif
        }

        uint8_t ResolveTagId(uint8_t explicitTag, const ThreadHeapState &tls) noexcept
        {
            if (explicitTag != 0u) {
                return explicitTag;
            }
            return tls.tagDepth > 0u ? tls.tagStack[tls.tagDepth - 1u] : 0u;
        }

        void NotifyReclaimListeners(SkyMemPressureLevel level) noexcept
        {
            for (uint32_t i = 0; i < kMaxReclaimHooks; ++i) {
                auto &hook = gRuntime.reclaimHooks[i];
                if (hook.state.load(std::memory_order_acquire) != kHookActive) {
                    continue;
                }
                SkyMemReclaimFn fn = nullptr;
                void           *ud = nullptr;
                gRuntime.hookLock.lock();
                if (hook.state.load(std::memory_order_relaxed) == kHookActive && hook.fn != nullptr) {
                    fn = hook.fn;
                    ud = hook.userData;
                    hook.inFlight.fetch_add(1u, std::memory_order_acq_rel);
                }
                gRuntime.hookLock.unlock();
                if (fn != nullptr) {
                    fn(level, ud);
                    hook.inFlight.fetch_sub(1u, std::memory_order_release);
                }
            }
        }
    } // namespace

} // namespace sky::detail

extern "C" {

void *SkyMem_Alloc(size_t size, size_t alignment, uint8_t moduleId, uint8_t tagId)
{
    auto         &tls       = sky::detail::GetThreadState();
    const uint8_t activeTag = sky::detail::ResolveTagId(tagId, tls);
    void         *ptr       = sky::detail::gRuntime.heap.Alloc(size, alignment, moduleId, activeTag, tls);
    if (ptr == nullptr && size > 0) [[unlikely]] {
        // Deterministic no-throw OOM path: trim idle memory once and retry.
        SkyMem_Trim(SKY_MEM_PRESSURE_CRITICAL);
        ptr = sky::detail::gRuntime.heap.Alloc(size, alignment, moduleId, activeTag, tls);
    }
#ifdef TRACY_ENABLE
    if (ptr != nullptr && tls.inTrackerHook == 0u) {
        tls.inTrackerHook = 1u;
        const size_t usable = sky::detail::gRuntime.heap.UsableSize(ptr);
        TracyAllocN(ptr, usable, SkyMem_GetTagName(activeTag));
        tls.inTrackerHook = 0u;
    }
#endif
    return ptr;
}

void *SkyMem_Realloc(void *ptr, size_t newSize, size_t alignment, uint8_t moduleId, uint8_t tagId)
{
    auto         &tls       = sky::detail::GetThreadState();
    const uint8_t activeTag = sky::detail::ResolveTagId(tagId, tls);
#ifdef TRACY_ENABLE
    if (ptr != nullptr && tls.inTrackerHook == 0u) {
        tls.inTrackerHook = 1u;
        TracyFreeN(ptr, SkyMem_GetTagName(activeTag));
        tls.inTrackerHook = 0u;
    }
#endif
    void *result = sky::detail::gRuntime.heap.Realloc(ptr, newSize, alignment, moduleId, activeTag, tls);
    if (result == nullptr && newSize > 0) [[unlikely]] {
        SkyMem_Trim(SKY_MEM_PRESSURE_CRITICAL);
        result = sky::detail::gRuntime.heap.Realloc(ptr, newSize, alignment, moduleId, activeTag, tls);
    }
#ifdef TRACY_ENABLE
    if (result != nullptr && tls.inTrackerHook == 0u) {
        tls.inTrackerHook = 1u;
        const size_t usable = sky::detail::gRuntime.heap.UsableSize(result);
        TracyAllocN(result, usable, SkyMem_GetTagName(activeTag));
        tls.inTrackerHook = 0u;
    }
#endif
    return result;
}

void SkyMem_Free(void *ptr)
{
    if (ptr == nullptr) {
        return;
    }
    auto &tls = sky::detail::GetThreadState();
#ifdef TRACY_ENABLE
    if (tls.inTrackerHook == 0u) {
        tls.inTrackerHook = 1u;
        TracyFreeN(ptr, SkyMem_GetTagName(sky::detail::ResolveTagId(0, tls)));
        tls.inTrackerHook = 0u;
    }
#endif
    sky::detail::gRuntime.heap.Free(ptr, tls);
}

size_t SkyMem_UsableSize(const void *ptr)
{
    return sky::detail::gRuntime.heap.UsableSize(ptr);
}

void *SkyMem_OperatorNew(size_t size, size_t alignment, uint8_t moduleId)
{
    void *ptr = SkyMem_Alloc(size == 0 ? 1 : size, alignment, moduleId, 0);
    if (ptr == nullptr) [[unlikely]] {
        std::fprintf(stderr,
                     "[SkyMemory] Fatal OOM: module=%s size=%zu align=%zu\n",
                     SkyMem_GetModuleName(moduleId),
                     size,
                     alignment);
        std::fflush(stderr);
        std::abort();
    }
    return ptr;
}

void *SkyMem_AllocChunk(size_t chunkBytes, uint8_t moduleId, uint8_t tagId)
{
    auto &tls = sky::detail::GetThreadState();
    void *ptr = sky::detail::gRuntime.heap.AllocChunk(chunkBytes, tls.slotId);
    if (ptr == nullptr) [[unlikely]] {
        SkyMem_Trim(SKY_MEM_PRESSURE_CRITICAL);
        ptr = sky::detail::gRuntime.heap.AllocChunk(chunkBytes, tls.slotId);
    }
#if SKY_MEMORY_TRACKING
    if (ptr != nullptr && tls.statShard != nullptr) {
        const uint8_t activeTag = sky::detail::ResolveTagId(tagId, tls);
        tls.statShard->Credit(sky::detail::PackAllocMeta(moduleId, activeTag), chunkBytes);
    }
#else
    (void)moduleId;
    (void)tagId;
#endif
    return ptr;
}

void SkyMem_FreeChunk(void *chunk, size_t chunkBytes, uint8_t moduleId, uint8_t tagId)
{
    if (chunk == nullptr) {
        return;
    }
    auto &tls = sky::detail::GetThreadState();
#if SKY_MEMORY_TRACKING
    if (tls.statShard != nullptr) {
        const uint8_t activeTag = sky::detail::ResolveTagId(tagId, tls);
        tls.statShard->Debit(sky::detail::PackAllocMeta(moduleId, activeTag), chunkBytes);
    }
#else
    (void)moduleId;
    (void)tagId;
#endif
    sky::detail::gRuntime.heap.FreeChunk(chunk, chunkBytes, tls.slotId);
}

uint8_t SkyMem_RegisterModule(const char *name)
{
    if (name == nullptr || name[0] == '\0') {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    sky::detail::EnsureBuiltinNamesLocked();
    for (uint32_t i = 0; i < rt.moduleCount; ++i) {
        if (std::strncmp(rt.moduleNames[i].name, name, sky::detail::kMaxNameLen - 1) == 0) {
            rt.registryLock.unlock();
            return static_cast<uint8_t>(i);
        }
    }
    uint8_t id = 0;
    if (rt.moduleCount < SKY_MEM_MAX_MODULES) {
        id = static_cast<uint8_t>(rt.moduleCount);
        sky::detail::CopyFixedName(rt.moduleNames[id].name, sky::detail::kMaxNameLen, name);
        ++rt.moduleCount;
    }
    rt.registryLock.unlock();
    return id;
}

const char *SkyMem_GetModuleName(uint8_t moduleId)
{
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    sky::detail::EnsureBuiltinNamesLocked();
    const char *result = moduleId < rt.moduleCount ? rt.moduleNames[moduleId].name : "Unknown";
    rt.registryLock.unlock();
    return result;
}

uint8_t SkyMem_RegisterTag(const char *name)
{
    if (name == nullptr || name[0] == '\0') {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    sky::detail::EnsureBuiltinNamesLocked();
    for (uint32_t i = 0; i < rt.tagCount; ++i) {
        if (std::strncmp(rt.tagNames[i].name, name, sky::detail::kMaxNameLen - 1) == 0) {
            rt.registryLock.unlock();
            return static_cast<uint8_t>(i);
        }
    }
    uint8_t id = 0;
    if (rt.tagCount < SKY_MEM_MAX_TAGS) {
        id = static_cast<uint8_t>(rt.tagCount);
        sky::detail::CopyFixedName(rt.tagNames[id].name, sky::detail::kMaxNameLen, name);
        ++rt.tagCount;
    }
    rt.registryLock.unlock();
    return id;
}

const char *SkyMem_GetTagName(uint8_t tagId)
{
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    sky::detail::EnsureBuiltinNamesLocked();
    const char *result = tagId < rt.tagCount ? rt.tagNames[tagId].name : "Default";
    rt.registryLock.unlock();
    return result;
}

void SkyMem_PushTag(uint8_t tagId)
{
    auto &tls = sky::detail::GetThreadState();
    if (tls.tagDepth < SKY_MEM_TAG_STACK_DEPTH) {
        tls.tagStack[tls.tagDepth] = tagId;
    }
    ++tls.tagDepth;
}

void SkyMem_PopTag(void)
{
    auto &tls = sky::detail::GetThreadState();
    if (tls.tagDepth > 0u) {
        --tls.tagDepth;
    }
}

uint8_t SkyMem_CurrentTag(void)
{
    auto &tls = sky::detail::GetThreadState();
    if (tls.tagDepth == 0u) {
        return 0u;
    }
    const uint8_t idx = tls.tagDepth <= SKY_MEM_TAG_STACK_DEPTH ? static_cast<uint8_t>(tls.tagDepth - 1u)
                                                                : static_cast<uint8_t>(SKY_MEM_TAG_STACK_DEPTH - 1u);
    return tls.tagStack[idx];
}

uint32_t SkyMem_GetThreadSlotId(void)
{
    return sky::detail::GetThreadState().slotId;
}

void *SkyMem_GetThreadUserData(void)
{
    return sky::detail::GetThreadState().userData;
}

void SkyMem_SetThreadUserData(void *userData, SkyMemThreadDetachFn destructor)
{
    auto &tls              = sky::detail::GetThreadState();
    tls.userData           = userData;
    tls.userDataDestructor = destructor;
}

void SkyMem_FlushCurrentThread(void)
{
    auto &tls = sky::detail::GetThreadState();
    sky::detail::gRuntime.heap.FlushThreadCache(tls);
}

uint32_t SkyMem_RegisterThreadDetachHook(SkyMemThreadDetachFn fn, void *userData)
{
    if (fn == nullptr) {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.hookLock.lock();
    for (uint32_t i = 0; i < sky::detail::kMaxDetachHooks; ++i) {
        auto &hook = rt.detachHooks[i];
        if (hook.state.load(std::memory_order_relaxed) == sky::detail::kHookFree) {
            hook.fn       = fn;
            hook.userData = userData;
            hook.state.store(sky::detail::kHookActive, std::memory_order_release);
            rt.hookLock.unlock();
            return i + 1u;
        }
    }
    rt.hookLock.unlock();
    return 0;
}

void SkyMem_UnregisterThreadDetachHook(uint32_t hookId)
{
    if (hookId == 0u || hookId > sky::detail::kMaxDetachHooks) {
        return;
    }
    auto &rt = sky::detail::gRuntime;
    rt.hookLock.lock();
    auto &hook = rt.detachHooks[hookId - 1u];
    if (hook.state.load(std::memory_order_relaxed) != sky::detail::kHookActive) {
        rt.hookLock.unlock();
        return;
    }
    hook.state.store(sky::detail::kHookDraining, std::memory_order_release);
    hook.fn       = nullptr;
    hook.userData = nullptr;
    rt.hookLock.unlock();

    sky::detail::WaitHookInFlight(hook.inFlight);

    rt.hookLock.lock();
    hook.state.store(sky::detail::kHookFree, std::memory_order_release);
    rt.hookLock.unlock();
}

void SkyMem_FoldStats(void)
{
    auto &rt = sky::detail::gRuntime;
    rt.foldLock.lock();

    int64_t  modLive[SKY_MEM_MAX_MODULES]{};
    uint64_t modAlloc[SKY_MEM_MAX_MODULES]{};
    uint64_t modFree[SKY_MEM_MAX_MODULES]{};
    int64_t  tagLive[SKY_MEM_MAX_TAGS]{};
    uint64_t tagAlloc[SKY_MEM_MAX_TAGS]{};
    uint64_t tagFree[SKY_MEM_MAX_TAGS]{};

    for (uint32_t i = 0; i < SKY_MEM_MAX_MODULES; ++i) {
        modLive[i]  = rt.retiredModules[i].liveBytesDelta;
        modAlloc[i] = rt.retiredModules[i].allocCount;
        modFree[i]  = rt.retiredModules[i].freeCount;
    }
    for (uint32_t i = 0; i < SKY_MEM_MAX_TAGS; ++i) {
        tagLive[i]  = rt.retiredTags[i].liveBytesDelta;
        tagAlloc[i] = rt.retiredTags[i].allocCount;
        tagFree[i]  = rt.retiredTags[i].freeCount;
    }

    rt.shardLock.lock();
    for (const auto *shard = rt.allShardsHead; shard != nullptr; shard = shard->next) {
        if (shard->active.load(std::memory_order_acquire) == 0u) {
            continue;
        }
        for (uint32_t i = 0; i < SKY_MEM_MAX_MODULES; ++i) {
            modLive[i] += shard->modules[i].liveBytesDelta;
            modAlloc[i] += shard->modules[i].allocCount;
            modFree[i] += shard->modules[i].freeCount;
        }
        for (uint32_t i = 0; i < SKY_MEM_MAX_TAGS; ++i) {
            tagLive[i] += shard->tags[i].liveBytesDelta;
            tagAlloc[i] += shard->tags[i].allocCount;
            tagFree[i] += shard->tags[i].freeCount;
        }
    }
    rt.shardLock.unlock();

    uint64_t totalLive  = 0;
    uint64_t totalAlloc = 0;
    uint64_t totalFree  = 0;

    for (uint32_t i = 0; i < SKY_MEM_MAX_MODULES; ++i) {
        const uint64_t clampedLive  = modLive[i] > 0 ? static_cast<uint64_t>(modLive[i]) : 0u;
        rt.foldedModules[i].liveBytes  = clampedLive;
        rt.foldedModules[i].peakBytes  = std::max(rt.foldedModules[i].peakBytes, clampedLive);
        rt.foldedModules[i].allocCount = modAlloc[i];
        rt.foldedModules[i].freeCount  = modFree[i];
        totalLive += clampedLive;
        totalAlloc += modAlloc[i];
        totalFree += modFree[i];
    }

    for (uint32_t i = 0; i < SKY_MEM_MAX_TAGS; ++i) {
        const uint64_t clampedLive = tagLive[i] > 0 ? static_cast<uint64_t>(tagLive[i]) : 0u;
        rt.foldedTags[i].liveBytes  = clampedLive;
        rt.foldedTags[i].peakBytes  = std::max(rt.foldedTags[i].peakBytes, clampedLive);
        rt.foldedTags[i].allocCount = tagAlloc[i];
        rt.foldedTags[i].freeCount  = tagFree[i];
    }

    const auto chunkStats             = rt.heap.GetChunkPoolStats();
    rt.foldedGlobal.totalLiveBytes    = totalLive;
    rt.foldedGlobal.totalPeakBytes    = std::max(rt.foldedGlobal.totalPeakBytes, totalLive);
    rt.foldedGlobal.totalAllocCount   = totalAlloc;
    rt.foldedGlobal.totalFreeCount    = totalFree;
    rt.foldedGlobal.chunkPoolHotBytes = chunkStats.hotBytes;
    rt.foldedGlobal.chunkPoolColdBytes = chunkStats.coldBytes;
    rt.foldedGlobal.chunkPoolInUseBytes = chunkStats.inUseBytes;
    rt.foldedGlobal.largeLiveBytes    = rt.heap.GetLargeLiveBytes();

    rt.registryLock.lock();
    sky::detail::EnsureBuiltinNamesLocked();
    rt.foldedGlobal.registeredModuleCount = rt.moduleCount;
    rt.foldedGlobal.registeredTagCount    = rt.tagCount;
    rt.registryLock.unlock();

    rt.foldLock.unlock();
}

void SkyMem_GetGlobalStats(SkyMemGlobalStats *outStats)
{
    if (outStats == nullptr) {
        return;
    }
    auto &rt = sky::detail::gRuntime;
    rt.foldLock.lock();
    *outStats = rt.foldedGlobal;
    rt.foldLock.unlock();
}

int SkyMem_GetModuleStats(uint8_t moduleId, SkyMemBucketStats *outStats)
{
    if (outStats == nullptr) {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    const uint32_t count = rt.moduleCount;
    rt.registryLock.unlock();
    if (moduleId >= count) {
        return 0;
    }
    rt.foldLock.lock();
    *outStats = rt.foldedModules[moduleId];
    rt.foldLock.unlock();
    return 1;
}

int SkyMem_GetTagStats(uint8_t tagId, SkyMemBucketStats *outStats)
{
    if (outStats == nullptr) {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.registryLock.lock();
    const uint32_t count = rt.tagCount;
    rt.registryLock.unlock();
    if (tagId >= count) {
        return 0;
    }
    rt.foldLock.lock();
    *outStats = rt.foldedTags[tagId];
    rt.foldLock.unlock();
    return 1;
}

uint64_t SkyMem_Trim(SkyMemPressureLevel level)
{
    auto &tls = sky::detail::GetThreadState();
    if (level >= SKY_MEM_PRESSURE_HIGH) {
        sky::detail::gRuntime.heap.FlushThreadCache(tls);
    }
    const uint64_t reclaimed = sky::detail::gRuntime.heap.Trim(level);
    if (level == SKY_MEM_PRESSURE_CRITICAL) {
        sky::detail::NotifyReclaimListeners(level);
    }
    return reclaimed;
}

uint32_t SkyMem_RegisterReclaimListener(SkyMemReclaimFn fn, void *userData)
{
    if (fn == nullptr) {
        return 0;
    }
    auto &rt = sky::detail::gRuntime;
    rt.hookLock.lock();
    for (uint32_t i = 0; i < sky::detail::kMaxReclaimHooks; ++i) {
        auto &hook = rt.reclaimHooks[i];
        if (hook.state.load(std::memory_order_relaxed) == sky::detail::kHookFree) {
            hook.fn       = fn;
            hook.userData = userData;
            hook.state.store(sky::detail::kHookActive, std::memory_order_release);
            rt.hookLock.unlock();
            return i + 1u;
        }
    }
    rt.hookLock.unlock();
    return 0;
}

void SkyMem_UnregisterReclaimListener(uint32_t listenerId)
{
    if (listenerId == 0u || listenerId > sky::detail::kMaxReclaimHooks) {
        return;
    }
    auto &rt = sky::detail::gRuntime;
    rt.hookLock.lock();
    auto &hook = rt.reclaimHooks[listenerId - 1u];
    if (hook.state.load(std::memory_order_relaxed) != sky::detail::kHookActive) {
        rt.hookLock.unlock();
        return;
    }
    hook.state.store(sky::detail::kHookDraining, std::memory_order_release);
    hook.fn       = nullptr;
    hook.userData = nullptr;
    rt.hookLock.unlock();

    sky::detail::WaitHookInFlight(hook.inFlight);

    rt.hookLock.lock();
    hook.state.store(sky::detail::kHookFree, std::memory_order_release);
    rt.hookLock.unlock();
}

void SkyMem_SetStompGuardEnabled(int enabled)
{
    sky::detail::gRuntime.heap.SetStompGuardEnabled(enabled != 0);
}

int SkyMem_IsStompGuardEnabled(void)
{
    return sky::detail::gRuntime.heap.IsStompGuardEnabled() ? 1 : 0;
}

} // extern "C"
