//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/MemoryRuntime.h>

#include <cstddef>
#include <cstdint>

namespace sky {

    enum class PageAccess : uint8_t {
        NONE       = 0,
        READ_ONLY  = 1,
        READ_WRITE = 2,
        END
    };

    struct SystemMemoryInfo {
        uint64_t pageSize               = 4096;
        uint64_t allocationGranularity  = 65536;
        uint64_t totalPhysicalBytes     = 0;
        uint64_t availablePhysicalBytes = 0;
    };

    // Platform L0 virtual memory primitive. All methods are no-throw and safe before Engine Init.
    class SKY_MEMORY_API VirtualMemory {
    public:
        static SystemMemoryInfo QuerySystemInfo() noexcept;

        // Reserves contiguous address space with no physical pages committed.
        // alignment must be 0 (uses allocationGranularity) or a power of two.
        static void *Reserve(size_t size, size_t alignment = 65536) noexcept;

        static bool Commit(void *addr, size_t size, PageAccess access = PageAccess::READ_WRITE) noexcept;
        static bool Decommit(void *addr, size_t size) noexcept;
        static void Release(void *addr, size_t size) noexcept;
        static bool Protect(void *addr, size_t size, PageAccess access) noexcept;
    };

} // namespace sky
