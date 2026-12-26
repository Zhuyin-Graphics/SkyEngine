#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>

#include <cstdint>
#include <mutex>
#include <variant>
#include <vector>

namespace sky::aurora {

    // Thread-safe generational bindless slot allocator partitioning resource and sampler index spaces.
    class BindlessSlotTable final {
    public:
        BindlessSlotTable() = default;
        BindlessSlotTable(uint32_t maxResources, uint32_t maxSamplers) : resourceCap(maxResources), samplerCap(maxSamplers)
        {
        }

        void Reset(uint32_t maxResources, uint32_t maxSamplers) noexcept
        {
            std::lock_guard lock(mutex);
            resourceCap = maxResources;
            samplerCap  = maxSamplers;
            resources.Clear();
            samplers.Clear();
        }

        std::variant<FrameError, BindlessHandle> Allocate(BindlessResourceKind kind, uint64_t ownerTag = 0)
        {
            if (!IsValidBindlessResourceKind(kind)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid bindless resource kind"};
            }
            std::lock_guard lock(mutex);
            if (kind == BindlessResourceKind::SAMPLER) {
                return samplers.Allocate(samplerCap, kind, ownerTag, "Bindless sampler table exhausted");
            }
            return resources.Allocate(resourceCap, kind, ownerTag, "Bindless resource table exhausted");
        }

        FrameOperationResult Free(BindlessHandle handle, uint64_t *outOwnerTag = nullptr) noexcept
        {
            if (!handle.IsValid() || !IsValidBindlessResourceKind(handle.kind)) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Invalid bindless handle"};
            }
            std::lock_guard lock(mutex);
            if (handle.kind == BindlessResourceKind::SAMPLER) {
                return samplers.Free(handle, outOwnerTag, true);
            }
            return resources.Free(handle, outOwnerTag, true);
        }

        // Invalidates handle immediately while deferring index reuse until FinishRetire runs.
        FrameOperationResult BeginRetire(BindlessHandle handle, uint64_t *outOwnerTag = nullptr) noexcept
        {
            if (!handle.IsValid() || !IsValidBindlessResourceKind(handle.kind)) {
                return FrameError{FrameErrorCode::STALE_LEASE, "Invalid bindless handle"};
            }
            std::lock_guard lock(mutex);
            if (handle.kind == BindlessResourceKind::SAMPLER) {
                return samplers.Free(handle, outOwnerTag, false);
            }
            return resources.Free(handle, outOwnerTag, false);
        }

        void FinishRetire(BindlessResourceKind kind, uint32_t index) noexcept
        {
            if (!IsValidBindlessResourceKind(kind)) {
                return;
            }
            std::lock_guard lock(mutex);
            if (kind == BindlessResourceKind::SAMPLER) {
                samplers.RecycleIndex(index);
            } else {
                resources.RecycleIndex(index);
            }
        }

        uint32_t ResourceCapacity() const noexcept
        {
            std::lock_guard lock(mutex);
            return resourceCap;
        }

        uint32_t SamplerCapacity() const noexcept
        {
            std::lock_guard lock(mutex);
            return samplerCap;
        }

        uint32_t LiveResourceCount() const noexcept
        {
            std::lock_guard lock(mutex);
            return resources.alive;
        }

        uint32_t LiveSamplerCount() const noexcept
        {
            std::lock_guard lock(mutex);
            return samplers.alive;
        }

        uint32_t LiveTotalCount() const noexcept
        {
            std::lock_guard lock(mutex);
            return resources.alive + samplers.alive;
        }

        void Clear() noexcept
        {
            std::lock_guard lock(mutex);
            resources.Clear();
            samplers.Clear();
        }

    private:
        struct Entry {
            BindlessResourceKind kind       = BindlessResourceKind::END;
            uint32_t             generation = 1;
            uint64_t             ownerTag   = 0;
            bool                 alive      = false;
        };

        struct Space {
            std::vector<Entry>    slots;
            std::vector<uint32_t> freeList;
            uint32_t              alive = 0;

            std::variant<FrameError, BindlessHandle>
            Allocate(uint32_t capacity, BindlessResourceKind kind, uint64_t ownerTag, const char *oomMsg)
            {
                if (capacity == 0u) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, oomMsg};
                }
                uint32_t idx = 0;
                if (!freeList.empty()) {
                    idx = freeList.back();
                    freeList.pop_back();
                } else {
                    if (slots.size() >= capacity) {
                        return FrameError{FrameErrorCode::OUT_OF_MEMORY, oomMsg};
                    }
                    idx = static_cast<uint32_t>(slots.size());
                    slots.emplace_back();
                }
                auto &entry    = slots[idx];
                entry.kind     = kind;
                entry.ownerTag = ownerTag;
                entry.alive    = true;
                ++alive;
                return BindlessHandle{idx, entry.generation, kind};
            }

            FrameOperationResult Free(BindlessHandle handle, uint64_t *outOwnerTag, bool recycleNow) noexcept
            {
                if (handle.index >= slots.size()) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Bindless handle index out of range"};
                }
                auto &entry = slots[handle.index];
                if (!entry.alive || entry.generation != handle.generation || entry.kind != handle.kind) {
                    return FrameError{FrameErrorCode::STALE_LEASE, "Stale or mismatched bindless handle"};
                }
                if (outOwnerTag) {
                    *outOwnerTag = entry.ownerTag;
                }
                entry.alive      = false;
                entry.ownerTag   = 0;
                entry.kind       = BindlessResourceKind::END;
                entry.generation = entry.generation == UINT32_MAX ? 1u : entry.generation + 1u;
                if (recycleNow) {
                    freeList.push_back(handle.index);
                }
                if (alive > 0u) {
                    --alive;
                }
                return FrameOperationComplete{};
            }

            void RecycleIndex(uint32_t index) noexcept
            {
                if (index < slots.size() && !slots[index].alive) {
                    freeList.push_back(index);
                }
            }

            void Clear() noexcept
            {
                slots.clear();
                freeList.clear();
                alive = 0;
            }
        };

        mutable std::mutex mutex;
        uint32_t           resourceCap = 0;
        uint32_t           samplerCap  = 0;
        Space              resources;
        Space              samplers;
    };

} // namespace sky::aurora
