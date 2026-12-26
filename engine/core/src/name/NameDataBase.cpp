//
// Created by blues on 2024/11/22.
//

#include "NameDataBase.h"
#include "NameAllocator.h"

#include <core/memory/Memory.h>
#include <core/name/Name.h>
#include <core/platform/Platform.h>

#include <cstring>
#include <mutex>
#include <new>

namespace sky {

    namespace {
        constexpr uint32_t kInitialTableCapacity = 1024u;
    } // namespace

    NameDataBase::NameDataBase()
        : allocator(new NameAllocator(), [](NameAllocator *ptr) { delete ptr; })
    {
        currentTable.store(AllocateTable(kInitialTableCapacity), std::memory_order_release);
    }

    NameDataBase::~NameDataBase()
    {
        Table *active = currentTable.exchange(nullptr, std::memory_order_acq_rel);
        DestroyTable(active);
        for (Table *oldTable : retiredTables) {
            DestroyTable(oldTable);
        }
        retiredTables.clear();
    }

    NameDataBase::Table *NameDataBase::AllocateTable(uint32_t capacity) noexcept
    {
        if (capacity == 0u || (capacity & (capacity - 1u)) != 0u || capacity > (SIZE_MAX / sizeof(Slot))) {
            return nullptr;
        }
        void *rawTable = MemoryManager::Alloc(sizeof(Table), alignof(Table), MemoryTag::NameTable);
        if (rawTable == nullptr) {
            return nullptr;
        }
        void *rawSlots = MemoryManager::Alloc(static_cast<size_t>(capacity) * sizeof(Slot), alignof(Slot), MemoryTag::NameTable);
        if (rawSlots == nullptr) {
            MemoryManager::Free(rawTable);
            return nullptr;
        }
        auto *slots = static_cast<Slot *>(rawSlots);
        for (uint32_t i = 0u; i < capacity; ++i) {
            new (&slots[i]) Slot();
        }
        auto *table     = new (rawTable) Table();
        table->capacity = capacity;
        table->mask     = capacity - 1u;
        table->count    = 0u;
        table->slots    = slots;
        return table;
    }

    void NameDataBase::DestroyTable(Table *table) noexcept
    {
        if (table == nullptr) {
            return;
        }
        if (table->slots != nullptr) {
            for (uint32_t i = 0u; i < table->capacity; ++i) {
                table->slots[i].~Slot();
            }
            MemoryManager::Free(table->slots);
            table->slots = nullptr;
        }
        table->~Table();
        MemoryManager::Free(table);
    }

    const NameDataBase::Slot *NameDataBase::FindSlot(const Table *table, uint32_t hash) const noexcept
    {
        if (table == nullptr || table->capacity == 0u) {
            return nullptr;
        }
        uint32_t idx = hash & table->mask;
        for (uint32_t probe = 0u; probe < table->capacity; ++probe) {
            const Slot    &slot = table->slots[idx];
            const uint32_t st   = slot.state.load(std::memory_order_acquire);
            if (st == 0u) {
                return nullptr;
            }
            if (slot.hash == hash) {
                return &slot;
            }
            idx = (idx + 1u) & table->mask;
        }
        return nullptr;
    }

    bool NameDataBase::GrowTableLocked() noexcept
    {
        Table         *oldTable    = currentTable.load(std::memory_order_relaxed);
        const uint32_t oldCapacity = oldTable != nullptr ? oldTable->capacity : 0u;
        if (oldCapacity > (UINT32_MAX / 2u)) {
            return false;
        }
        const uint32_t newCapacity = oldCapacity == 0u ? kInitialTableCapacity : (oldCapacity * 2u);
        Table         *newTable    = AllocateTable(newCapacity);
        if (newTable == nullptr) {
            return false;
        }

        if (oldTable != nullptr) {
            for (uint32_t i = 0u; i < oldTable->capacity; ++i) {
                const Slot &src = oldTable->slots[i];
                if (src.state.load(std::memory_order_relaxed) == 0u) {
                    continue;
                }
                uint32_t dstIdx = src.hash & newTable->mask;
                while (newTable->slots[dstIdx].state.load(std::memory_order_relaxed) != 0u) {
                    dstIdx = (dstIdx + 1u) & newTable->mask;
                }
                Slot &dst  = newTable->slots[dstIdx];
                dst.hash   = src.hash;
                dst.offset = src.offset;
                dst.length = src.length;
                dst.state.store(1u, std::memory_order_relaxed);
                ++newTable->count;
            }
            retiredTables.push_back(oldTable);
        }

        currentTable.store(newTable, std::memory_order_release);
        return true;
    }

    NameEntryHandle NameDataBase::FetchOrRegister(const char *ch)
    {
        if (ch == nullptr) {
            return 0u;
        }
        const size_t length = std::strlen(ch);
        SKY_ASSERT(length + 1u <= NameAllocator::MAX_NAME_LEN);
        if (length + 1u > NameAllocator::MAX_NAME_LEN) {
            return 0u;
        }
        const NameEntryHandle handle = Name::Hash(ch, static_cast<uint32_t>(length));

        // Wait-free fast path for already-registered names.
        const Table *table = currentTable.load(std::memory_order_acquire);
        if (const Slot *existing = FindSlot(table, handle); existing != nullptr) {
#if NAME_COLLISION_DETECT
            SKY_ASSERT(std::string_view(allocator->VisitOffset(existing->offset), existing->length) == std::string_view(ch, length));
#endif
            return handle;
        }

        std::lock_guard<SpinLock> lock(insertLock);
        Table                    *mutTable = currentTable.load(std::memory_order_relaxed);
        if (const Slot *existing = FindSlot(mutTable, handle); existing != nullptr) {
#if NAME_COLLISION_DETECT
            SKY_ASSERT(std::string_view(allocator->VisitOffset(existing->offset), existing->length) == std::string_view(ch, length));
#endif
            return handle;
        }

        if (mutTable == nullptr ||
            static_cast<uint64_t>(mutTable->count + 1u) * 10u > static_cast<uint64_t>(mutTable->capacity) * 6u) {
            if (!GrowTableLocked()) {
                return 0u;
            }
            mutTable = currentTable.load(std::memory_order_relaxed);
        }

        uint32_t offset = 0u;
        char    *dst    = nullptr;
        if (!allocator->AllocateOffset(static_cast<uint16_t>(length + 1u), offset, dst)) {
            return 0u;
        }
        if (length > 0u) {
            std::memcpy(dst, ch, length);
        }
        dst[length] = '\0';

        uint32_t idx = handle & mutTable->mask;
        while (mutTable->slots[idx].state.load(std::memory_order_relaxed) != 0u) {
            idx = (idx + 1u) & mutTable->mask;
        }
        Slot &slot  = mutTable->slots[idx];
        slot.hash   = handle;
        slot.offset = offset;
        slot.length = static_cast<uint16_t>(length);
        // Release-publish only after string bytes and metadata are completely written.
        slot.state.store(1u, std::memory_order_release);
        ++mutTable->count;
        return handle;
    }

    std::string_view NameDataBase::GetStr(NameEntryHandle handle) const
    {
        const Table *table = currentTable.load(std::memory_order_acquire);
        if (const Slot *slot = FindSlot(table, handle); slot != nullptr) {
            return std::string_view(allocator->VisitOffset(slot->offset), slot->length);
        }
        return {};
    }

} // namespace sky
