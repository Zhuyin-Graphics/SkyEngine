//
// Created on 2026/12/20.
//

#include <core/memory/VirtualLinearArena.h>
#include <core/memory/VirtualMemory.h>
#include <core/util/Memory.h>

#include <algorithm>

namespace sky {

    VirtualLinearArena::VirtualLinearArena(size_t inReserveBytes, size_t inCommitStep) noexcept
    {
        const auto   info        = VirtualMemory::QuerySystemInfo();
        const size_t granularity = static_cast<size_t>(info.allocationGranularity);
        const size_t pageSize    = static_cast<size_t>(info.pageSize);
        if (granularity == 0u || pageSize == 0u) {
            return;
        }
        const size_t rawCommit   = std::max(inCommitStep, pageSize);
        const size_t alignedStep = Align(rawCommit, pageSize);
        const size_t rawReserve  = std::max(inReserveBytes, granularity);
        const size_t alignedRes  = Align(rawReserve, granularity);
        if (alignedStep < rawCommit || alignedRes < rawReserve) {
            return;
        }
        commitStep    = alignedStep;
        reservedBytes = alignedRes;

        void *mem = VirtualMemory::Reserve(reservedBytes, granularity);
        if (mem == nullptr) {
            reservedBytes = 0;
            return;
        }
        base = static_cast<uint8_t *>(mem);
    }

    VirtualLinearArena::~VirtualLinearArena() noexcept
    {
        ReleaseBacking();
    }

    VirtualLinearArena::VirtualLinearArena(VirtualLinearArena &&other) noexcept
        : base(other.base)
        , reservedBytes(other.reservedBytes)
        , committedBytes(other.committedBytes)
        , usedBytes(other.usedBytes)
        , commitStep(other.commitStep)
    {
        other.base           = nullptr;
        other.reservedBytes  = 0;
        other.committedBytes = 0;
        other.usedBytes      = 0;
    }

    VirtualLinearArena &VirtualLinearArena::operator=(VirtualLinearArena &&other) noexcept
    {
        if (this != &other) {
            ReleaseBacking();
            base                 = other.base;
            reservedBytes        = other.reservedBytes;
            committedBytes       = other.committedBytes;
            usedBytes            = other.usedBytes;
            commitStep           = other.commitStep;
            other.base           = nullptr;
            other.reservedBytes  = 0;
            other.committedBytes = 0;
            other.usedBytes      = 0;
        }
        return *this;
    }

    void VirtualLinearArena::ReleaseBacking() noexcept
    {
        if (base != nullptr) {
            if (committedBytes > 0u) {
                SKY_ASAN_UNPOISON(base, committedBytes);
            }
            VirtualMemory::Release(base, reservedBytes);
            base           = nullptr;
            reservedBytes  = 0;
            committedBytes = 0;
            usedBytes      = 0;
        }
    }

    void *VirtualLinearArena::Allocate(size_t size, size_t alignment) noexcept
    {
        if (base == nullptr) {
            return nullptr;
        }
        if (alignment == 0u) {
            alignment = 1u;
        }
        if ((alignment & (alignment - 1u)) != 0u) {
            return nullptr;
        }

        const uintptr_t baseAddr    = reinterpret_cast<uintptr_t>(base);
        const uintptr_t curAddr     = baseAddr + usedBytes;
        const uintptr_t alignedAddr = Align(curAddr, static_cast<uintptr_t>(alignment));
        if (alignedAddr < curAddr) {
            return nullptr;
        }
        const size_t alignedOff = static_cast<size_t>(alignedAddr - baseAddr);
        if (alignedOff > reservedBytes || size > reservedBytes - alignedOff) {
            return nullptr;
        }
        const size_t required = alignedOff + size;
        if (required > committedBytes) {
            const size_t roundedCommit = Align(required, commitStep);
            const size_t targetCommit  = (roundedCommit < required || roundedCommit > reservedBytes) ? reservedBytes : roundedCommit;
            const size_t delta         = targetCommit - committedBytes;
            if (!VirtualMemory::Commit(base + committedBytes, delta, PageAccess::READ_WRITE)) {
                return nullptr;
            }
            SKY_ASAN_POISON(base + committedBytes, delta);
            committedBytes = targetCommit;
        }

        usedBytes = required;
        if (size > 0u) {
            SKY_ASAN_UNPOISON(base + alignedOff, size);
        }
        return base + alignedOff;
    }

    void VirtualLinearArena::Reset(bool decommitExtra) noexcept
    {
        if (base == nullptr) {
            return;
        }
        if (decommitExtra && committedBytes > commitStep) {
            SKY_ASAN_UNPOISON(base + commitStep, committedBytes - commitStep);
            if (VirtualMemory::Decommit(base + commitStep, committedBytes - commitStep)) {
                committedBytes = commitStep;
            }
        }
        if (committedBytes > 0u) {
            SKY_ASAN_POISON(base, committedBytes);
        }
        usedBytes = 0;
    }

    void VirtualLinearArena::RewindTo(size_t newUsedBytes) noexcept
    {
        if (base == nullptr || newUsedBytes >= usedBytes) {
            return;
        }
        SKY_ASAN_POISON(base + newUsedBytes, usedBytes - newUsedBytes);
        usedBytes = newUsedBytes;
    }

    AtomicVirtualLinearArena::AtomicVirtualLinearArena(size_t inReserveBytes, size_t inCommitStep) noexcept
    {
        const auto   info        = VirtualMemory::QuerySystemInfo();
        const size_t granularity = static_cast<size_t>(info.allocationGranularity);
        const size_t pageSize    = static_cast<size_t>(info.pageSize);
        if (granularity == 0u || pageSize == 0u) {
            return;
        }
        const size_t rawCommit   = std::max(inCommitStep, pageSize);
        const size_t alignedStep = Align(rawCommit, pageSize);
        const size_t rawReserve  = std::max(inReserveBytes, granularity);
        const size_t alignedRes  = Align(rawReserve, granularity);
        if (alignedStep < rawCommit || alignedRes < rawReserve) {
            return;
        }
        commitStep    = alignedStep;
        reservedBytes = alignedRes;

        void *mem = VirtualMemory::Reserve(reservedBytes, granularity);
        if (mem == nullptr) {
            reservedBytes = 0;
            return;
        }
        base = static_cast<uint8_t *>(mem);
    }

    AtomicVirtualLinearArena::~AtomicVirtualLinearArena() noexcept
    {
        if (base != nullptr) {
            VirtualMemory::Release(base, reservedBytes);
            base = nullptr;
        }
    }

    bool AtomicVirtualLinearArena::EnsureCommitted(size_t requiredBytes) noexcept
    {
        if (requiredBytes <= committedBytes.load(std::memory_order_acquire)) [[likely]] {
            return true;
        }
        commitLock.lock();
        const size_t curCommitted = committedBytes.load(std::memory_order_relaxed);
        bool         ok           = true;
        if (requiredBytes > curCommitted) {
            const size_t roundedCommit = Align(requiredBytes, commitStep);
            const size_t targetCommit  = (roundedCommit < requiredBytes || roundedCommit > reservedBytes) ? reservedBytes : roundedCommit;
            const size_t delta         = targetCommit - curCommitted;
            ok                         = VirtualMemory::Commit(base + curCommitted, delta, PageAccess::READ_WRITE);
            if (ok) {
                committedBytes.store(targetCommit, std::memory_order_release);
            }
        }
        commitLock.unlock();
        return ok;
    }

    void *AtomicVirtualLinearArena::Allocate(size_t size, size_t alignment, size_t *outOffset) noexcept
    {
        if (base == nullptr) {
            return nullptr;
        }
        if (alignment == 0u) {
            alignment = 1u;
        }
        if ((alignment & (alignment - 1u)) != 0u) {
            return nullptr;
        }

        const uintptr_t baseAddr   = reinterpret_cast<uintptr_t>(base);
        size_t          curOff     = usedBytes.load(std::memory_order_relaxed);
        size_t          alignedOff = 0;
        size_t          nextOff    = 0;
        for (;;) {
            const uintptr_t curAddr     = baseAddr + curOff;
            const uintptr_t alignedAddr = Align(curAddr, static_cast<uintptr_t>(alignment));
            if (alignedAddr < curAddr) {
                return nullptr;
            }
            alignedOff = static_cast<size_t>(alignedAddr - baseAddr);
            if (alignedOff > reservedBytes || size > reservedBytes - alignedOff) {
                return nullptr;
            }
            nextOff = alignedOff + size;
            if (usedBytes.compare_exchange_weak(curOff, nextOff, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                break;
            }
        }

        if (!EnsureCommitted(nextOff)) {
            return nullptr;
        }
        if (outOffset != nullptr) {
            *outOffset = alignedOff;
        }
        return base + alignedOff;
    }

} // namespace sky
