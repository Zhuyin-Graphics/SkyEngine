#pragma once

#include <aurora/renderer/RenderResourceHandles.h>

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Fixed-page generational SlotMap; existing slot addresses never relocate across multi-page growth.
    template <class Tag, class Entry, uint32_t PageSize = 1024>
    class PagedSlotMap final {
    public:
        static constexpr uint32_t kPageSize = PageSize;
        using Handle                        = ResourceHandle<Tag>;

        struct Slot {
            uint32_t generation = 1;
            bool     alive      = false;
            Entry    value{};
        };

        // Insert or bind a Host-allocated generational handle at its exact slot index.
        Entry *InsertAt(Handle handle, Entry value)
        {
            if (!handle.IsValid()) {
                return nullptr;
            }
            const uint32_t pageIdx = handle.index / kPageSize;
            const uint32_t slotIdx = handle.index % kPageSize;
            if (!EnsurePage(pageIdx)) {
                return nullptr;
            }
            Slot &slot = (*pages[pageIdx])[slotIdx];
            if (slot.alive && slot.generation != handle.generation) {
                return nullptr;
            }
            if (!slot.alive) {
                ++aliveCount;
            }
            slot.alive      = true;
            slot.generation = handle.generation;
            slot.value      = std::move(value);
            return &slot.value;
        }

        // Allocate a Coordinator-owned handle directly inside this SlotMap.
        std::pair<Handle, Entry *> Emplace(Entry value)
        {
            uint32_t idx = 0;
            if (!freeList.empty()) {
                idx = freeList.back();
                freeList.pop_back();
            } else {
                if (nextIndex == std::numeric_limits<uint32_t>::max()) {
                    return {{}, nullptr};
                }
                idx = nextIndex++;
            }
            const uint32_t pageIdx = idx / kPageSize;
            const uint32_t slotIdx = idx % kPageSize;
            if (!EnsurePage(pageIdx)) {
                return {{}, nullptr};
            }
            Slot &slot = (*pages[pageIdx])[slotIdx];
            if (slot.generation == 0u) {
                slot.generation = 1u;
            }
            slot.alive = true;
            slot.value = std::move(value);
            ++aliveCount;
            return {Handle{idx, slot.generation}, &slot.value};
        }

        Entry *Find(Handle handle) noexcept
        {
            if (!handle.IsValid()) {
                return nullptr;
            }
            const uint32_t pageIdx = handle.index / kPageSize;
            if (pageIdx >= pages.size()) {
                return nullptr;
            }
            Slot &slot = (*pages[pageIdx])[handle.index % kPageSize];
            if (!slot.alive || slot.generation != handle.generation) {
                return nullptr;
            }
            return &slot.value;
        }

        const Entry *Find(Handle handle) const noexcept
        {
            if (!handle.IsValid()) {
                return nullptr;
            }
            const uint32_t pageIdx = handle.index / kPageSize;
            if (pageIdx >= pages.size()) {
                return nullptr;
            }
            const Slot &slot = (*pages[pageIdx])[handle.index % kPageSize];
            if (!slot.alive || slot.generation != handle.generation) {
                return nullptr;
            }
            return &slot.value;
        }

        // Direct index lookup for intrusive O(1) LRU traversal without storing generation twice.
        Entry *FindByIndex(uint32_t index, Handle *outHandle = nullptr) noexcept
        {
            const uint32_t pageIdx = index / kPageSize;
            if (pageIdx >= pages.size()) {
                return nullptr;
            }
            Slot &slot = (*pages[pageIdx])[index % kPageSize];
            if (!slot.alive) {
                return nullptr;
            }
            if (outHandle) {
                *outHandle = Handle{index, slot.generation};
            }
            return &slot.value;
        }

        bool Erase(Handle handle, bool recycleToFreeList = false)
        {
            if (!handle.IsValid()) {
                return false;
            }
            const uint32_t pageIdx = handle.index / kPageSize;
            if (pageIdx >= pages.size()) {
                return false;
            }
            Slot &slot = (*pages[pageIdx])[handle.index % kPageSize];
            if (!slot.alive || slot.generation != handle.generation) {
                return false;
            }
            slot.alive = false;
            slot.value = {};
            if (aliveCount > 0) {
                --aliveCount;
            }
            if (recycleToFreeList) {
                if (slot.generation == std::numeric_limits<uint32_t>::max()) {
                    slot.generation = 0u; // Generation exhausted; permanently retire slot.
                } else {
                    ++slot.generation;
                    freeList.push_back(handle.index);
                }
            }
            return true;
        }

        template <class Fn>
        void ForEachAlive(Fn &&fn)
        {
            for (uint32_t p = 0; p < static_cast<uint32_t>(pages.size()); ++p) {
                auto &page = *pages[p];
                for (uint32_t s = 0; s < kPageSize; ++s) {
                    if (page[s].alive) {
                        const uint32_t idx = p * kPageSize + s;
                        fn(Handle{idx, page[s].generation}, page[s].value);
                    }
                }
            }
        }

        template <class Fn>
        void ForEachAlive(Fn &&fn) const
        {
            for (uint32_t p = 0; p < static_cast<uint32_t>(pages.size()); ++p) {
                const auto &page = *pages[p];
                for (uint32_t s = 0; s < kPageSize; ++s) {
                    if (page[s].alive) {
                        const uint32_t idx = p * kPageSize + s;
                        fn(Handle{idx, page[s].generation}, page[s].value);
                    }
                }
            }
        }

        void Clear() noexcept
        {
            pages.clear();
            freeList.clear();
            nextIndex  = 0;
            aliveCount = 0;
        }

        uint32_t AliveCount() const noexcept
        {
            return aliveCount;
        }

        uint32_t PageCount() const noexcept
        {
            return static_cast<uint32_t>(pages.size());
        }

    private:
        using Page = std::array<Slot, kPageSize>;

        bool EnsurePage(uint32_t pageIdx)
        {
            if (pageIdx >= 65536u) {
                return false;
            }
            while (pages.size() <= pageIdx) {
                pages.push_back(std::make_unique<Page>());
            }
            return true;
        }

        std::vector<std::unique_ptr<Page>> pages;
        std::vector<uint32_t>              freeList;
        uint32_t                           nextIndex  = 0;
        uint32_t                           aliveCount = 0;
    };

} // namespace sky::aurora
