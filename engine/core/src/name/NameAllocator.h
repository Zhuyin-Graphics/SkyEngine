//
// Created by blues on 2024/11/22.
//

#pragma once

#include <core/memory/VirtualLinearArena.h>
#include <core/name/NameTypes.h>

#include <cstdint>

namespace sky {

    class NameAllocator {
    public:
        NameAllocator()  = default;
        ~NameAllocator() = default;

        static constexpr uint32_t BLOCK_SIZE   = 65536;
        static constexpr uint32_t MAX_NAME_LEN = BLOCK_SIZE - sizeof(NameStorageHeader);

        NameStorageHandle Allocate(uint16_t len);
        bool              AllocateOffset(uint16_t len, uint32_t &outOffset, char *&outPtr) noexcept;

        char       *Visit(const NameStorageHandle &handle);
        const char *Visit(const NameStorageHandle &handle) const;
        char       *VisitOffset(uint32_t offset) noexcept;
        const char *VisitOffset(uint32_t offset) const noexcept;

    private:
        AtomicVirtualLinearArena arena;
    };

} // namespace sky
