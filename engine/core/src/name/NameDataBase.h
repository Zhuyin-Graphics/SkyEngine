//
// Created by blues on 2024/11/22.
//

#pragma once

#include <core/environment/Singleton.h>
#include <core/name/NameTypes.h>
#include <core/template/SpinLock.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#ifndef NAME_COLLISION_DETECT
    #define NAME_COLLISION_DETECT 1
#endif

namespace sky {
    class NameAllocator;

    class NameDataBase : public Singleton<NameDataBase> {
    public:
        NameDataBase();
        ~NameDataBase() override;

        NameEntryHandle FetchOrRegister(const char *ch);

        std::string_view GetStr(NameEntryHandle handle) const;

    private:
        struct Slot {
            std::atomic<uint32_t> state{0u};
            uint32_t              hash   = 0u;
            uint32_t              offset = 0u;
            uint16_t              length = 0u;
        };

        struct Table {
            uint32_t capacity = 0u;
            uint32_t mask     = 0u;
            uint32_t count    = 0u;
            Slot    *slots    = nullptr;
        };

        static Table *AllocateTable(uint32_t capacity) noexcept;
        static void   DestroyTable(Table *table) noexcept;
        const Slot   *FindSlot(const Table *table, uint32_t hash) const noexcept;
        bool          GrowTableLocked() noexcept;

        std::unique_ptr<NameAllocator, void (*)(NameAllocator *)> allocator;
        std::atomic<Table *>                                      currentTable{nullptr};
        SpinLock                                                  insertLock;
        // Old tables stay immutable for wait-free readers until ~NameDataBase().
        std::vector<Table *>                                      retiredTables;
    };

} // namespace sky

