//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/MemoryRuntime.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <utility>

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

    class ScopedMemoryTag {
    public:
        explicit ScopedMemoryTag(MemoryTag tag) noexcept
        {
            SkyMem_PushTag(static_cast<uint8_t>(tag));
        }

        explicit ScopedMemoryTag(uint8_t rawTagId) noexcept
        {
            SkyMem_PushTag(rawTagId);
        }

        ~ScopedMemoryTag() noexcept
        {
            SkyMem_PopTag();
        }

        ScopedMemoryTag(const ScopedMemoryTag &)            = delete;
        ScopedMemoryTag &operator=(const ScopedMemoryTag &) = delete;
    };

    class IMemoryReclaimListener {
    public:
        virtual ~IMemoryReclaimListener()                                 = default;
        virtual void OnMemoryReclaim(SkyMemPressureLevel level) noexcept = 0;
    };

    class MemoryManager {
    public:
        static void *Alloc(size_t size, size_t alignment = alignof(std::max_align_t), MemoryTag tag = MemoryTag::Default) noexcept
        {
            return SkyMem_Alloc(size, alignment, 0, static_cast<uint8_t>(tag));
        }

        static void *Realloc(void     *ptr,
                             size_t    newSize,
                             size_t    alignment = alignof(std::max_align_t),
                             MemoryTag tag       = MemoryTag::Default) noexcept
        {
            return SkyMem_Realloc(ptr, newSize, alignment, 0, static_cast<uint8_t>(tag));
        }

        static void Free(void *ptr) noexcept
        {
            SkyMem_Free(ptr);
        }

        static size_t UsableSize(const void *ptr) noexcept
        {
            return SkyMem_UsableSize(ptr);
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

        static void              TickFrame() noexcept;
        static uint64_t          Trim(SkyMemPressureLevel level) noexcept;
        static void              OnPlatformLowMemory(bool critical = true) noexcept;
        static SkyMemGlobalStats GetGlobalStats(bool foldFirst = true) noexcept;
        static bool              GetModuleStats(uint8_t moduleId, SkyMemBucketStats &outStats) noexcept;
        static bool              GetTagStats(MemoryTag tag, SkyMemBucketStats &outStats) noexcept;
        static uint8_t           RegisterCustomTag(const char *name) noexcept;
        static uint32_t          RegisterReclaimListener(IMemoryReclaimListener *listener) noexcept;
        static void              UnregisterReclaimListener(uint32_t listenerId) noexcept;
        static std::string       FormatDump(bool byTag = false);
    };

} // namespace sky

#define SKY_MEM_TAG_SCOPE_CONCAT_IMPL(a, b) a##b
#define SKY_MEM_TAG_SCOPE_CONCAT(a, b)      SKY_MEM_TAG_SCOPE_CONCAT_IMPL(a, b)
#define SKY_MEM_TAG_SCOPE(tag)              ::sky::ScopedMemoryTag SKY_MEM_TAG_SCOPE_CONCAT(skyMemTagScope_, __LINE__)(tag)
