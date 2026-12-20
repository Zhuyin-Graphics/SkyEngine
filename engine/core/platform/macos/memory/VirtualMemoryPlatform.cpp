//
// Created on 2026/12/20.
//

#include <core/memory/VirtualMemory.h>
#include <core/platform/Platform.h>
#include <core/util/Memory.h>

#include <algorithm>
#include <mach/mach.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#if defined(SKY_PLATFORM_IOS)
    #include <os/proc.h>
#endif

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

        bool ToPosixProt(PageAccess access, int &outProt) noexcept
        {
            switch (access) {
            case PageAccess::NONE:
                outProt = PROT_NONE;
                return true;
            case PageAccess::READ_ONLY:
                outProt = PROT_READ;
                return true;
            case PageAccess::READ_WRITE:
                outProt = PROT_READ | PROT_WRITE;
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
        const long       rawPageSize = ::sysconf(_SC_PAGESIZE);
        info.pageSize                = rawPageSize > 0 ? static_cast<uint64_t>(rawPageSize) : 16384ULL;
        info.allocationGranularity   = std::max<uint64_t>(info.pageSize, 65536ULL);

        uint64_t memSize     = 0;
        size_t   memSizeLen  = sizeof(memSize);
        if (::sysctlbyname("hw.memsize", &memSize, &memSizeLen, nullptr, 0) == 0) {
            info.totalPhysicalBytes = memSize;
        }

#if defined(SKY_PLATFORM_IOS)
        info.availablePhysicalBytes = static_cast<uint64_t>(os_proc_available_memory());
#else
        vm_statistics64_data_t vmStats{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        if (::host_statistics64(::mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vmStats), &count) == KERN_SUCCESS) {
            const uint64_t availPages   = static_cast<uint64_t>(vmStats.free_count) + static_cast<uint64_t>(vmStats.inactive_count);
            info.availablePhysicalBytes = availPages * info.pageSize;
        }
#endif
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

        const size_t effectiveAlign = std::max(requestedAlign, granularity);
        if (effectiveAlign <= pageSize) {
            void *ptr = ::mmap(nullptr, alignedSize, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
            return ptr == MAP_FAILED ? nullptr : ptr;
        }

        if (alignedSize > static_cast<size_t>(-1) - effectiveAlign) {
            return nullptr;
        }
        const size_t reserveBytes = alignedSize + effectiveAlign;
        void        *raw          = ::mmap(nullptr, reserveBytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (raw == MAP_FAILED) {
            return nullptr;
        }

        const uintptr_t rawAddr     = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t alignedAddr = Align(rawAddr, static_cast<uintptr_t>(effectiveAlign));
        const size_t    prefixBytes = static_cast<size_t>(alignedAddr - rawAddr);
        const size_t    suffixBytes = reserveBytes - prefixBytes - alignedSize;

        if (prefixBytes > 0) {
            ::munmap(raw, prefixBytes);
        }
        if (suffixBytes > 0) {
            ::munmap(reinterpret_cast<void *>(alignedAddr + alignedSize), suffixBytes);
        }
        return reinterpret_cast<void *>(alignedAddr);
    }

    bool VirtualMemory::Commit(void *addr, size_t size, PageAccess access) noexcept
    {
        int prot = PROT_NONE;
        if (!ToPosixProt(access, prot)) {
            return false;
        }
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
        if (::mprotect(pageStart, spanBytes, prot) != 0) {
            return false;
        }
#if defined(MADV_FREE_REUSE)
        if (access != PageAccess::NONE) {
            (void)::madvise(pageStart, spanBytes, MADV_FREE_REUSE);
        }
#endif
        return true;
    }

    bool VirtualMemory::Decommit(void *addr, size_t size) noexcept
    {
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
#if defined(MADV_FREE_REUSABLE)
        const bool advised = ::madvise(pageStart, spanBytes, MADV_FREE_REUSABLE) == 0 ||
                             ::madvise(pageStart, spanBytes, MADV_DONTNEED) == 0;
#else
        const bool advised = ::madvise(pageStart, spanBytes, MADV_DONTNEED) == 0;
#endif
        const bool protectedOk = ::mprotect(pageStart, spanBytes, PROT_NONE) == 0;
        return advised && protectedOk;
    }

    void VirtualMemory::Release(void *addr, size_t size) noexcept
    {
        if (addr == nullptr || size == 0) {
            return;
        }
        const auto info        = QuerySystemInfo();
        size_t     alignedSize = 0;
        if (!AlignUpChecked(size, static_cast<size_t>(info.pageSize), alignedSize)) {
            return;
        }
        ::munmap(addr, alignedSize);
    }

    bool VirtualMemory::Protect(void *addr, size_t size, PageAccess access) noexcept
    {
        int prot = PROT_NONE;
        if (!ToPosixProt(access, prot)) {
            return false;
        }
        const auto info      = QuerySystemInfo();
        void      *pageStart = nullptr;
        size_t     spanBytes = 0;
        if (!ComputePageRange(addr, size, static_cast<size_t>(info.pageSize), pageStart, spanBytes)) {
            return false;
        }
        return ::mprotect(pageStart, spanBytes, prot) == 0;
    }

} // namespace sky::mem
