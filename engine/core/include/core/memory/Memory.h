//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/MemoryRuntime.h>
#include <core/memory/VirtualMemory.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <utility>

#if !SKY_USE_CUSTOM_MEMORY
    #include <cstdlib>
    #include <cstring>
#endif

namespace sky {

    // Must remain aligned 1:1 with kBuiltinTags[] in MemoryRuntime.cpp.
    enum class MemoryTag : uint8_t {
        Default = 0,
        Core,
        Async,
        ECS,
        NameTable,
        Reflection,
        Asset,
        AuroraRHI,
        AuroraRDG,
        AuroraScene,
        Animation,
        Particle,
        Physics,
        Navigation,
        Audio,
        Network,
        Terrain,
        Vegetation,
        Editor,
        Script,
        TempScratch,
        FrameArena,
        ThirdParty,
        END
    };

#if !SKY_USE_CUSTOM_MEMORY
    namespace detail {

        struct SystemAllocHeader {
            void  *rawBase;
            size_t requestedSize;
        };

        inline void *SystemAlignedAlloc(size_t size, size_t alignment) noexcept
        {
            const size_t reqSize = (size == 0u) ? 1u : size;
            const size_t align   = (alignment == 0u) ? alignof(std::max_align_t) : alignment;
            if ((align & (align - 1u)) != 0u) {
                return nullptr;
            }
            const size_t effectiveAlign = align < alignof(SystemAllocHeader) ? alignof(SystemAllocHeader) : align;
            const size_t overhead       = sizeof(SystemAllocHeader) + (effectiveAlign - 1u);
            if (reqSize > SIZE_MAX - overhead) {
                return nullptr;
            }

            void *raw = std::malloc(reqSize + overhead);
            if (raw == nullptr) {
                return nullptr;
            }

            const uintptr_t baseAddr    = reinterpret_cast<uintptr_t>(raw);
            const uintptr_t alignedAddr = (baseAddr + sizeof(SystemAllocHeader) + effectiveAlign - 1u) & ~(effectiveAlign - 1u);
            new (reinterpret_cast<void *>(alignedAddr - sizeof(SystemAllocHeader))) SystemAllocHeader{raw, reqSize};
            return reinterpret_cast<void *>(alignedAddr);
        }

        inline void SystemAlignedFree(void *ptr) noexcept
        {
            if (ptr == nullptr) {
                return;
            }
            const auto *hdr = reinterpret_cast<const SystemAllocHeader *>(
                reinterpret_cast<uintptr_t>(ptr) - sizeof(SystemAllocHeader));
            std::free(hdr->rawBase);
        }

        inline size_t SystemAlignedUsableSize(const void *ptr) noexcept
        {
            if (ptr == nullptr) {
                return 0u;
            }
            const auto *hdr = reinterpret_cast<const SystemAllocHeader *>(
                reinterpret_cast<uintptr_t>(ptr) - sizeof(SystemAllocHeader));
            return hdr->requestedSize;
        }

        inline void *SystemAlignedRealloc(void *ptr, size_t newSize, size_t alignment) noexcept
        {
            if (alignment != 0u && (alignment & (alignment - 1u)) != 0u) {
                return nullptr;
            }
            if (ptr == nullptr) {
                return SystemAlignedAlloc(newSize, alignment);
            }
            if (newSize == 0u) {
                SystemAlignedFree(ptr);
                return nullptr;
            }
            const size_t oldSize = SystemAlignedUsableSize(ptr);
            void        *next    = SystemAlignedAlloc(newSize, alignment);
            if (next == nullptr) {
                return nullptr;
            }
            const size_t copyBytes = oldSize < newSize ? oldSize : newSize;
            std::memcpy(next, ptr, copyBytes);
            SystemAlignedFree(ptr);
            return next;
        }

    } // namespace detail
#endif

    class ScopedMemoryTag {
    public:
        explicit ScopedMemoryTag(MemoryTag tag) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SkyMem_PushTag(static_cast<uint8_t>(tag));
#else
            static_cast<void>(tag);
#endif
        }

        explicit ScopedMemoryTag(uint8_t rawTagId) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SkyMem_PushTag(rawTagId);
#else
            static_cast<void>(rawTagId);
#endif
        }

        ~ScopedMemoryTag() noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SkyMem_PopTag();
#endif
        }

        ScopedMemoryTag(const ScopedMemoryTag &)            = delete;
        ScopedMemoryTag &operator=(const ScopedMemoryTag &) = delete;
    };

    class IMemoryReclaimListener {
    public:
        virtual ~IMemoryReclaimListener()                                 = default;
        virtual void OnMemoryReclaim(SkyMemPressureLevel level) noexcept = 0;
    };

    // Unified memory entry point; all SKY_USE_CUSTOM_MEMORY switch fallbacks converge here.
    class MemoryManager {
    public:
        static constexpr bool IsCustomAllocatorEnabled() noexcept
        {
            return SKY_USE_CUSTOM_MEMORY != 0;
        }

        static void *Alloc(size_t size, size_t alignment = alignof(std::max_align_t), MemoryTag tag = MemoryTag::Default) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            return SkyMem_Alloc(size, alignment, 0, static_cast<uint8_t>(tag));
#else
            static_cast<void>(tag);
            return detail::SystemAlignedAlloc(size, alignment);
#endif
        }

        static void *Realloc(void     *ptr,
                             size_t    newSize,
                             size_t    alignment = alignof(std::max_align_t),
                             MemoryTag tag       = MemoryTag::Default) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            return SkyMem_Realloc(ptr, newSize, alignment, 0, static_cast<uint8_t>(tag));
#else
            static_cast<void>(tag);
            return detail::SystemAlignedRealloc(ptr, newSize, alignment);
#endif
        }

        static void Free(void *ptr) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SkyMem_Free(ptr);
#else
            detail::SystemAlignedFree(ptr);
#endif
        }

        static size_t UsableSize(const void *ptr) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            return SkyMem_UsableSize(ptr);
#else
            return detail::SystemAlignedUsableSize(ptr);
#endif
        }

        static void *AllocChunk(size_t chunkBytes, MemoryTag tag = MemoryTag::Default) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            return SkyMem_AllocChunk(chunkBytes, 0, static_cast<uint8_t>(tag));
#else
            static_cast<void>(tag);
            return detail::SystemAlignedAlloc(chunkBytes, chunkBytes);
#endif
        }

        static void FreeChunk(void *chunk, size_t chunkBytes, MemoryTag tag = MemoryTag::Default) noexcept
        {
#if SKY_USE_CUSTOM_MEMORY
            SkyMem_FreeChunk(chunk, chunkBytes, 0, static_cast<uint8_t>(tag));
#else
            static_cast<void>(chunkBytes);
            static_cast<void>(tag);
            detail::SystemAlignedFree(chunk);
#endif
        }

        template <typename T, typename... Args>
        static T *New(MemoryTag tag, Args &&...args) noexcept
        {
            void *raw = Alloc(sizeof(T), alignof(T), tag);
            if (raw == nullptr) {
                return nullptr;
            }
            return new (raw) T(std::forward<Args>(args)...);
        }

        template <typename T>
        static void Delete(T *ptr) noexcept
        {
            if (ptr == nullptr) {
                return;
            }
            ptr->~T();
            Free(ptr);
        }

#if SKY_USE_CUSTOM_MEMORY
        static void              TickFrame() noexcept;
        static uint64_t          Trim(SkyMemPressureLevel level) noexcept;
        static void              OnPlatformLowMemory(bool critical = true) noexcept;
        static SkyMemGlobalStats GetGlobalStats(bool foldFirst = true) noexcept;
        static bool              GetModuleStats(uint8_t moduleId, SkyMemBucketStats &outStats) noexcept;
        static bool              GetTagStats(MemoryTag tag, SkyMemBucketStats &outStats) noexcept;
        static uint8_t           RegisterCustomTag(const char *name) noexcept;
        static uint32_t          RegisterReclaimListener(IMemoryReclaimListener *listener) noexcept;
        static void              UnregisterReclaimListener(uint32_t listenerId) noexcept;
        static void              SetStompGuardEnabled(bool enabled) noexcept;
        static bool              IsStompGuardEnabled() noexcept;
        static std::string       FormatDump(bool byTag = false);
#else
        static void TickFrame() noexcept
        {
        }

        static uint64_t Trim(SkyMemPressureLevel) noexcept
        {
            return 0u;
        }

        static void OnPlatformLowMemory(bool = true) noexcept
        {
        }

        static SkyMemGlobalStats GetGlobalStats(bool = true) noexcept
        {
            return SkyMemGlobalStats{};
        }

        static bool GetModuleStats(uint8_t, SkyMemBucketStats &) noexcept
        {
            return false;
        }

        static bool GetTagStats(MemoryTag, SkyMemBucketStats &) noexcept
        {
            return false;
        }

        static uint8_t RegisterCustomTag(const char *) noexcept
        {
            return 0u;
        }

        static uint32_t RegisterReclaimListener(IMemoryReclaimListener *) noexcept
        {
            return 0u;
        }

        static void UnregisterReclaimListener(uint32_t) noexcept
        {
        }

        static void SetStompGuardEnabled(bool) noexcept
        {
        }

        static bool IsStompGuardEnabled() noexcept
        {
            return false;
        }

        static std::string FormatDump(bool = false)
        {
            return "SkyMemory disabled (system allocator)\n";
        }
#endif
    };

} // namespace sky

#define SKY_MEM_TAG_SCOPE_CONCAT_IMPL(a, b) a##b
#define SKY_MEM_TAG_SCOPE_CONCAT(a, b)      SKY_MEM_TAG_SCOPE_CONCAT_IMPL(a, b)
#define SKY_MEM_TAG_SCOPE(tag)              ::sky::ScopedMemoryTag SKY_MEM_TAG_SCOPE_CONCAT(skyMemTagScope_, __LINE__)(tag)
