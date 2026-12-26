//
// Created by blues on 2024/11/22.
//

#include "NameAllocator.h"

#include <core/platform/Platform.h>

namespace sky {

    bool NameAllocator::AllocateOffset(uint16_t len, uint32_t &outOffset, char *&outPtr) noexcept
    {
        size_t byteOffset = 0u;
        void  *raw        = arena.Allocate(len, 1u, &byteOffset);
        if (raw == nullptr || byteOffset > UINT32_MAX) {
            return false;
        }
        auto *dst = static_cast<char *>(raw);
        if (len > 0u) {
            dst[len - 1u] = '\0';
        }
        outOffset = static_cast<uint32_t>(byteOffset);
        outPtr    = dst;
        return true;
    }

    NameStorageHandle NameAllocator::Allocate(uint16_t len)
    {
        uint32_t offset = 0u;
        char    *ptr    = nullptr;
        const bool ok   = AllocateOffset(len, offset, ptr);
        SKY_ASSERT(ok);
        static_cast<void>(ok);
        static_cast<void>(ptr);
        return NameStorageHandle{
            static_cast<uint16_t>(offset >> 16u),
            static_cast<uint16_t>(offset & 0xFFFFu),
        };
    }

    char *NameAllocator::Visit(const NameStorageHandle &handle)
    {
        const uint32_t offset = (static_cast<uint32_t>(handle.block) << 16u) | static_cast<uint32_t>(handle.offset);
        return VisitOffset(offset);
    }

    const char *NameAllocator::Visit(const NameStorageHandle &handle) const
    {
        const uint32_t offset = (static_cast<uint32_t>(handle.block) << 16u) | static_cast<uint32_t>(handle.offset);
        return VisitOffset(offset);
    }

    char *NameAllocator::VisitOffset(uint32_t offset) noexcept
    {
        uint8_t *base = arena.GetBase();
        return base != nullptr ? reinterpret_cast<char *>(base + offset) : nullptr;
    }

    const char *NameAllocator::VisitOffset(uint32_t offset) const noexcept
    {
        const uint8_t *base = arena.GetBase();
        return base != nullptr ? reinterpret_cast<const char *>(base + offset) : nullptr;
    }

} // namespace sky
