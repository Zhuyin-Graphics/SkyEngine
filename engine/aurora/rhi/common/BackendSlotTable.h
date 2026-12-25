#pragma once

#include <aurora/backend/BackendTypes.h>
#include <core/environment/Singleton.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Process-wide cross-DLL monotonic device epoch allocator so every IRenderBackend gets a unique non-zero epoch.
    class BackendDeviceEpochCounter final : public sky::Singleton<BackendDeviceEpochCounter> {
    public:
        uint32_t Next() noexcept
        {
            uint32_t value = counter.fetch_add(1u, std::memory_order_relaxed);
            while (value == 0u)
                value = counter.fetch_add(1u, std::memory_order_relaxed);
            return value;
        }

    private:
        std::atomic_uint32_t counter{1u};
    };

    inline uint32_t NextBackendDeviceEpoch() noexcept
    {
        return BackendDeviceEpochCounter::Get()->Next();
    }

    // Generational and epoch-qualified slot table backing IRenderBackend value handles.
    template <class Tag, class Payload>
    class BackendSlotTable final {
    public:
        struct Slot {
            uint32_t generation = 1;
            uint32_t epoch      = 0;
            bool     alive      = false;
            Payload  payload{};
        };

        BackendHandle<Tag> Allocate(uint32_t epoch, Payload payload)
        {
            uint32_t index = 0;
            if (!freeList.empty()) {
                index = freeList.back();
                freeList.pop_back();
            } else {
                index = static_cast<uint32_t>(slots.size());
                slots.emplace_back();
            }
            auto &slot   = slots[index];
            slot.alive   = true;
            slot.epoch   = epoch;
            slot.payload = std::move(payload);
            ++aliveCount;
            return BackendHandle<Tag>{index, slot.generation, epoch};
        }

        Payload *Find(BackendHandle<Tag> handle, uint32_t currentEpoch) noexcept
        {
            if (!handle.IsValid() || handle.epoch != currentEpoch || handle.index >= slots.size())
                return nullptr;
            auto &slot = slots[handle.index];
            if (!slot.alive || slot.generation != handle.generation || slot.epoch != currentEpoch)
                return nullptr;
            return &slot.payload;
        }

        const Payload *Find(BackendHandle<Tag> handle, uint32_t currentEpoch) const noexcept
        {
            if (!handle.IsValid() || handle.epoch != currentEpoch || handle.index >= slots.size())
                return nullptr;
            const auto &slot = slots[handle.index];
            if (!slot.alive || slot.generation != handle.generation || slot.epoch != currentEpoch)
                return nullptr;
            return &slot.payload;
        }

        // Removes the slot and returns its payload so callers can destroy native GPU objects outside locks.
        std::optional<Payload> Take(BackendHandle<Tag> handle, uint32_t currentEpoch) noexcept
        {
            if (!handle.IsValid() || handle.epoch != currentEpoch || handle.index >= slots.size())
                return std::nullopt;
            auto &slot = slots[handle.index];
            if (!slot.alive || slot.generation != handle.generation || slot.epoch != currentEpoch)
                return std::nullopt;
            std::optional<Payload> removed(std::move(slot.payload));
            slot.payload    = {};
            slot.alive      = false;
            slot.generation = slot.generation == UINT32_MAX ? 1u : slot.generation + 1u;
            freeList.push_back(handle.index);
            --aliveCount;
            return removed;
        }

        bool Destroy(BackendHandle<Tag> handle, uint32_t currentEpoch) noexcept
        {
            return Take(handle, currentEpoch).has_value();
        }

        std::vector<Payload> TakeAll() noexcept
        {
            std::vector<Payload> removed;
            removed.reserve(aliveCount);
            for (auto &slot : slots) {
                if (slot.alive) {
                    removed.push_back(std::move(slot.payload));
                    slot.payload = {};
                    slot.alive   = false;
                }
            }
            slots.clear();
            freeList.clear();
            aliveCount = 0;
            return removed;
        }

        void Clear() noexcept
        {
            slots.clear();
            freeList.clear();
            aliveCount = 0;
        }

        uint32_t AliveCount() const noexcept
        {
            return aliveCount;
        }

        template <class Fn>
        void ForEachAlive(Fn &&fn)
        {
            for (uint32_t i = 0; i < slots.size(); ++i) {
                if (slots[i].alive)
                    fn(BackendHandle<Tag>{i, slots[i].generation, slots[i].epoch}, slots[i].payload);
            }
        }

    private:
        std::vector<Slot>     slots;
        std::vector<uint32_t> freeList;
        uint32_t              aliveCount = 0;
    };

} // namespace sky::aurora
