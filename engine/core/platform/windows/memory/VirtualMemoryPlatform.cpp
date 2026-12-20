//
// Created on 2026/12/20.
//

#include <core/memory/VirtualMemory.h>
#include <core/util/Memory.h>

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>

namespace sky::mem {

    namespace {
        bool IsPowerOfTwo(size_t value) noexcept
        {
            return value != 0 && (value & (value - 1)) == 0;
        }

        bool AlignUpChecked(size_t value, size_t alignment, size_t &out) noexcept
        {
            if (value > static_cast<size_t>(-1) - (alignment - 1)) {
                return false;
            }
            out = Align(value, alignment);
            return true;
        }

        bool ComputePageRange(void *addr, size_t size, size_t pageSize, void *&outStart, size_t &outBytes) noexcept
        {
            if (addr == nullptr || size == 0) {
                return false;
            }
            const uintptr_t rawStart  = reinterpret_cast<uintptr_t>(addr);
            const uintptr_t pageMask  = static_cast<uintptr_t>(pageSize - 1);
            const uintptr_t pageStart = rawStart & ~pageMask;
            const size_t    delta     = static_cast<size_t>(rawStart - pageStart);
            if (size > static_cast<size_t>(-1) - delta) {
                return false;
            }
            size_t spanBytes = 0;
            if (!AlignUpChecked(size + delta, pageSize, spanBytes)) {
                return false;
            }
            outStart = reinterpret_cast<void *>(pageStart);
            outBytes = spanBytes;
            return true;
        }

        bool ToWinProtect(PageAccess access, DWORD &outProtect) noexcept
        {
            switch (access) {
            case PageAccess::NONE:
                outProtect = PAGE_NOACCESS;
                return true;
            case PageAccess::READ_ONLY:
                outProtect = PAGE_READONLY;
                return true;
            case PageAccess::READ_WRITE:
                outProtect = PAGE_READWRITE;
                return true;
            case PageAccess::END:
                break;
            }
            return false;
        }
    } // namespace

    SystemMemoryInfo VirtualMemory::QuerySystemInfo() noexcept
    {
        SystemMemoryInfo info;
        SYSTEM_INFO      sysInfo{};
        ::GetSystemInfo(&sysInfo);
        info.pageSize              = sysInfo.dwPageSize > 0 ? static_cast<uint64_t>(sysInfo.dwPageSize) : 4096ULL;
        info.allocationGranularity = sysInfo.dwAllocationGranularity > 0
                                         ? static_cast<uint64_t>(sysInfo.dwAllocationGranularity)
                                         : 65536ULL;

        MEMORYSTATUSEX memStatus{};
        memStatus.dwLength = sizeof(memStatus);
        if (::GlobalMemoryStatusEx(&memStatus) != 0) {
            info.totalPhysicalBytes     = static_cast<uint64_t>(memStatus.ullTotalPhys);
            info.availablePhysicalBytes = static_cast<uint64_t>(memStatus.ullAvailPhys);
        }
        return info;
    }

    void *VirtualMemory::Reserve(size_t size, size_t alignment) noexcept
    {
        if (size == 0) {
            return nullptr;
        }

        const auto   info           = QuerySystemInfo();
        const size_t pageSize       = static_cast<size_t>(info.pageSize);
        const size_t granularity    = static_cast<size_t>(info.allocationGranularity);
        const size_t requestedAlign = alignment == 0 ? granularity : alignment;
        if (!IsPowerOfTwo(requestedAlign)) {
            return nullptr;
        }

        size_t alignedSize = 0;
        if (!AlignUpChecked(size, pageSize, alignedSize)) {
            return nullptr;
        }

        if (requestedAlign <= granularity) {
            return ::VirtualAlloc(nullptr, alignedSize, MEM_RESERVE, PAGE_NOACCESS);
        }

        if (alignedSize > static_cast<size_t>(-1) - requestedAlign) {
            return nullptr;
        }
        const size_t probeSize = alignedSize + requestedAlign;

        // Retry probing an aligned base when alignment exceeds Win32's 64 KiB granularity.
        for (int attempt = 0; attempt < 16; ++attempt) {
            void *probe = ::VirtualAlloc(nullptr, probeSize, MEM_RESERVE, PAGE_NOACCESS);
            if (probe == nullptr) {
                return nullptr;
            }
            const uintptr_t alignedAddr = Align(reinterpret_cast<uintptr_t>(probe), static_cast<uintptr_t>(requestedAlign));
            ::VirtualFree(probe, 0, MEM_RELEASE);

            void *reserved = ::VirtualAlloc(reinterpret_cast<void *>(alignedAddr), alignedSize, MEM_RESERVE, PAGE_NOACCESS);
            if (reserved != nullptr) {
                return reserved;
            }
        }
        return nullptr;
    }

    bool VirtualMemory::Commit(void *addr, size_t size, PageAccess access) noexcept
    {
        DWORD protect = PAGE_NOACCESS;
        if (!ToWinProtect(access, protect)) {
            return false;
        }
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
        return ::VirtualAlloc(pageStart, spanBytes, MEM_COMMIT, protect) != nullptr;
    }

    bool VirtualMemory::Decommit(void *addr, size_t size) noexcept
    {
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
        return ::VirtualFree(pageStart, spanBytes, MEM_DECOMMIT) != 0;
    }

    void VirtualMemory::Release(void *addr, size_t /*size*/) noexcept
    {
        if (addr == nullptr) {
            return;
        }
        ::VirtualFree(addr, 0, MEM_RELEASE);
    }

    bool VirtualMemory::Protect(void *addr, size_t size, PageAccess access) noexcept
    {
        DWORD protect = PAGE_NOACCESS;
        if (!ToWinProtect(access, protect)) {
            return false;
        }
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
        DWORD oldProtect = 0;
        return ::VirtualProtect(pageStart, spanBytes, protect, &oldProtect) != 0;
    }

} // namespace sky::mem
