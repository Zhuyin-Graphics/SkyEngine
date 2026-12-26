#pragma once

#include <aurora/backend/BackendTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rdg/FrozenFrameGraph.h>
#include <core/template/SpinLock.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    namespace detail {
        inline uint64_t HashFnvMix64(uint64_t hash, uint64_t value) noexcept
        {
            return (hash ^ value) * 1099511628211ull;
        }

        inline uint32_t CanonicalFloatBits(float value) noexcept
        {
            const float normalized = (value == 0.f) ? 0.f : value;
            return std::bit_cast<uint32_t>(normalized);
        }

        inline uint64_t HashSamplerDesc64(uint64_t hash, const BackendSamplerDesc &desc) noexcept
        {
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.magFilter));
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.minFilter));
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.mipmapMode));
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.addressModeU));
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.addressModeV));
            hash = HashFnvMix64(hash, static_cast<uint64_t>(desc.addressModeW));
            hash = HashFnvMix64(hash, CanonicalFloatBits(desc.minLod));
            hash = HashFnvMix64(hash, CanonicalFloatBits(desc.maxLod));
            hash = HashFnvMix64(hash, CanonicalFloatBits(desc.maxAnisotropy));
            hash = HashFnvMix64(hash, desc.anisotropyEnable ? 1ull : 0ull);
            return hash;
        }
    } // namespace detail

    enum class BindingGroupResourceKind : uint8_t {
        BUFFER = 0,
        IMAGE,
        END,
    };

    struct BindingGroupResourceEntry {
        uint32_t                 binding        = 0;
        BindingGroupResourceKind kind           = BindingGroupResourceKind::BUFFER;
        uint32_t                 handleIndex    = UINT32_MAX;
        uint32_t                 handleGen      = 0;
        uint64_t                 bindingVersion = 0;
        uint64_t                 offset         = 0;
        uint64_t                 range          = 0;
        RasterImageView          imageView{};
        uint32_t                 extraFlags     = 0;

        bool operator==(const BindingGroupResourceEntry &) const = default;
    };

    struct BindingGroupSamplerEntry {
        uint32_t           binding = 0;
        BackendSamplerDesc desc{};

        bool operator==(const BindingGroupSamplerEntry &) const = default;
    };

    // Content-addressed key for persistent Region 2 binding groups (dynamic offsets excluded).
    struct BindingGroupCacheKey {
        uint64_t                               layoutFingerprint = 0;
        uint32_t                               set               = 0;
        uint32_t                               descriptorCount   = 0;
        std::vector<BindingGroupResourceEntry> resources;
        std::vector<BindingGroupSamplerEntry>  samplers;
        uint64_t                               hash              = 0;

        void ComputeHash() noexcept
        {
            uint64_t h = 14695981039346656037ull;
            h          = detail::HashFnvMix64(h, layoutFingerprint);
            h          = detail::HashFnvMix64(h, (static_cast<uint64_t>(set) << 32u) | descriptorCount);
            h          = detail::HashFnvMix64(h, resources.size());
            for (const auto &r : resources) {
                h = detail::HashFnvMix64(h, (static_cast<uint64_t>(r.binding) << 8u) | static_cast<uint64_t>(r.kind));
                h = detail::HashFnvMix64(h, (static_cast<uint64_t>(r.handleGen) << 32u) | r.handleIndex);
                h = detail::HashFnvMix64(h, r.bindingVersion);
                h = detail::HashFnvMix64(h, r.offset);
                h = detail::HashFnvMix64(h, r.range);
                h = detail::HashFnvMix64(h, static_cast<uint64_t>(r.imageView.type));
                h = detail::HashFnvMix64(h, (static_cast<uint64_t>(r.imageView.baseMip) << 32u) | r.imageView.mipCount);
                h = detail::HashFnvMix64(h, (static_cast<uint64_t>(r.imageView.baseLayer) << 32u) | r.imageView.layerCount);
                h = detail::HashFnvMix64(h, r.extraFlags);
            }
            h = detail::HashFnvMix64(h, samplers.size());
            for (const auto &s : samplers) {
                h = detail::HashFnvMix64(h, s.binding);
                h = detail::HashSamplerDesc64(h, s.desc);
            }
            hash = h;
        }

        bool operator==(const BindingGroupCacheKey &other) const noexcept
        {
            return hash == other.hash && layoutFingerprint == other.layoutFingerprint && set == other.set &&
                   descriptorCount == other.descriptorCount && resources == other.resources && samplers == other.samplers;
        }
    };

    struct BindingGroupCacheKeyHash {
        size_t operator()(const BindingGroupCacheKey &key) const noexcept
        {
            return static_cast<size_t>(key.hash);
        }
    };

    struct SamplerTableCacheKey {
        std::vector<BackendSamplerDesc> samplers;
        uint64_t                        hash = 0;

        void ComputeHash() noexcept
        {
            uint64_t h = 14695981039346656037ull;
            h          = detail::HashFnvMix64(h, samplers.size());
            for (const auto &s : samplers) {
                h = detail::HashSamplerDesc64(h, s);
            }
            hash = h;
        }

        bool operator==(const SamplerTableCacheKey &other) const noexcept
        {
            return hash == other.hash && samplers == other.samplers;
        }
    };

    struct SamplerTableCacheKeyHash {
        size_t operator()(const SamplerTableCacheKey &key) const noexcept
        {
            return static_cast<size_t>(key.hash);
        }
    };

    // Power-of-two segregated block allocator for Region 2 persistent descriptor sub-ranges.
    class PowerOfTwoBlockAllocator final {
    public:
        static constexpr uint32_t kMaxClasses = 24u;

        explicit PowerOfTwoBlockAllocator(uint32_t baseOffsetIn = 0u, uint32_t capacityIn = 0u) noexcept
        {
            Reset(baseOffsetIn, capacityIn);
        }

        void Reset(uint32_t baseOffsetIn, uint32_t capacityIn) noexcept
        {
            baseOffset = baseOffsetIn;
            capacity   = capacityIn;
            bumpCursor = 0u;
            used       = 0u;
            for (auto &list : freeLists) {
                list.clear();
            }
        }

        static uint32_t RoundUpPow2(uint32_t count) noexcept
        {
            if (count <= 1u) {
                return count;
            }
            return std::bit_ceil(count);
        }

        std::optional<uint32_t> Allocate(uint32_t count, uint32_t *outBlockSize = nullptr) noexcept
        {
            if (count == 0u) {
                if (outBlockSize) {
                    *outBlockSize = 0u;
                }
                return baseOffset;
            }
            const uint32_t blockSize = RoundUpPow2(count);
            const uint32_t cls       = static_cast<uint32_t>(std::countr_zero(blockSize));
            if (cls >= kMaxClasses || blockSize > capacity) {
                return std::nullopt;
            }
            if (!freeLists[cls].empty()) {
                const uint32_t off = freeLists[cls].back();
                freeLists[cls].pop_back();
                used += blockSize;
                if (outBlockSize) {
                    *outBlockSize = blockSize;
                }
                return off;
            }
            if (capacity - bumpCursor >= blockSize) {
                const uint32_t off = baseOffset + bumpCursor;
                bumpCursor += blockSize;
                used += blockSize;
                if (outBlockSize) {
                    *outBlockSize = blockSize;
                }
                return off;
            }
            // Split the smallest available larger free block when bump space is exhausted.
            for (uint32_t larger = cls + 1u; larger < kMaxClasses; ++larger) {
                if (freeLists[larger].empty()) {
                    continue;
                }
                const uint32_t off = freeLists[larger].back();
                freeLists[larger].pop_back();
                for (uint32_t split = larger; split > cls; --split) {
                    const uint32_t halfSize = 1u << (split - 1u);
                    freeLists[split - 1u].push_back(off + halfSize);
                }
                used += blockSize;
                if (outBlockSize) {
                    *outBlockSize = blockSize;
                }
                return off;
            }
            return std::nullopt;
        }

        void Free(uint32_t offset, uint32_t blockSize) noexcept
        {
            if (blockSize == 0u || offset < baseOffset || offset >= baseOffset + capacity) {
                return;
            }
            const uint32_t pow2 = RoundUpPow2(blockSize);
            const uint32_t cls  = static_cast<uint32_t>(std::countr_zero(pow2));
            if (cls >= kMaxClasses) {
                return;
            }
            freeLists[cls].push_back(offset);
            used = used >= pow2 ? (used - pow2) : 0u;
        }

        uint32_t Capacity() const noexcept
        {
            return capacity;
        }

        uint32_t UsedCapacity() const noexcept
        {
            return used;
        }

        uint32_t FreeCapacity() const noexcept
        {
            return capacity >= used ? (capacity - used) : 0u;
        }

    private:
        uint32_t                                      baseOffset = 0u;
        uint32_t                                      capacity   = 0u;
        uint32_t                                      bumpCursor = 0u;
        uint32_t                                      used       = 0u;
        std::array<std::vector<uint32_t>, kMaxClasses> freeLists;
    };

    // Thread-safe Region 2 cross-frame binding-group / sampler-table cache with retire-gated LRU eviction.
    template <class ValueT, class KeyT = BindingGroupCacheKey, class KeyHashT = BindingGroupCacheKeyHash>
    class BindingGroupCache final {
    public:
        struct AcquireResult {
            ValueT value;
            bool   hit = false;
        };

        struct Stats {
            uint64_t hits         = 0;
            uint64_t misses       = 0;
            uint64_t evictions    = 0;
            size_t   entries      = 0;
            size_t   usedCapacity = 0;
            size_t   maxCapacity  = 0;
        };

        using DestroyCallback = std::function<void(ValueT &)>;

        explicit BindingGroupCache(size_t maxCapacityIn = 8192u, DestroyCallback destroyCb = {})
            : maxCapacity(maxCapacityIn), destroyCallback(std::move(destroyCb))
        {
        }

        ~BindingGroupCache()
        {
            Clear();
        }

        BindingGroupCache(const BindingGroupCache &)            = delete;
        BindingGroupCache &operator=(const BindingGroupCache &) = delete;

        void SetMaxCapacity(size_t newCapacity) noexcept
        {
            std::unique_lock lock(mutex);
            maxCapacity = newCapacity;
        }

        void SetDestroyCallback(DestroyCallback destroyCb)
        {
            std::unique_lock lock(mutex);
            destroyCallback = std::move(destroyCb);
        }

        // Acquires a cached entry under shared_mutex, materializing outside locks and gating eviction on IsRetired.
        template <class IsRetiredFn, class MaterializeFn>
        std::variant<FrameError, AcquireResult> Acquire(KeyT            key,
                                                        uint32_t        blockWeight,
                                                        SyncPoint       usePoint,
                                                        IsRetiredFn   &&isRetired,
                                                        MaterializeFn &&materialize)
        {
            const uint32_t weight = std::max(1u, blockWeight);
            {
                std::shared_lock lock(mutex);
                if (const auto it = index.find(&key); it != index.end()) {
                    Entry &entry = *it->second;
                    entry.lastUsedTick.store(accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                    if (usePoint.IsValid()) {
                        std::lock_guard<SpinLock> useLock(entry.lastUseLock);
                        entry.lastUse.Record(usePoint.timeline, usePoint.value);
                    }
                    hitCounter.fetch_add(1u, std::memory_order_relaxed);
                    return AcquireResult{entry.value, true};
                }
            }

            // Reclaim retired LRU entries before materializing so backing block allocators have room.
            if (!EnsureHeadroom(weight, isRetired)) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "BindingGroupCache capacity exhausted by in-flight entries"};
            }

            // Materialize native descriptors strictly outside the cache lock.
            auto built = materialize();
            if (auto *error = std::get_if<FrameError>(&built)) {
                return std::move(*error);
            }
            ValueT candidate = std::move(std::get<ValueT>(built));

            std::vector<ValueT> evicted;
            std::optional<ValueT> loser;
            std::optional<ValueT> winner;
            DestroyCallback       destroyCopy;
            bool                  inserted = false;
            {
                std::unique_lock lock(mutex);
                destroyCopy = destroyCallback;
                if (const auto it = index.find(&key); it != index.end()) {
                    Entry &entry = *it->second;
                    entry.lastUsedTick.store(accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                    if (usePoint.IsValid()) {
                        std::lock_guard<SpinLock> useLock(entry.lastUseLock);
                        entry.lastUse.Record(usePoint.timeline, usePoint.value);
                    }
                    hitCounter.fetch_add(1u, std::memory_order_relaxed);
                    winner.emplace(entry.value);
                    loser.emplace(std::move(candidate));
                } else {
                    EvictRetiredForWeightLocked(weight, isRetired, evicted);
                    if (maxCapacity == 0u || usedCapacity + weight > maxCapacity) {
                        loser.emplace(std::move(candidate));
                    } else {
                        const uint64_t tick = accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        entries.emplace_front(std::move(key), std::move(candidate), weight, tick, usePoint);
                        index.emplace(&entries.front().key, entries.begin());
                        usedCapacity += weight;
                        ++misses;
                        winner.emplace(entries.front().value);
                        inserted = true;
                    }
                }
            }

            if (destroyCopy) {
                if (loser) {
                    destroyCopy(*loser);
                }
                for (auto &val : evicted) {
                    destroyCopy(val);
                }
            }
            loser.reset();
            evicted.clear();

            if (!winner) {
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "BindingGroupCache capacity exhausted by in-flight entries"};
            }
            return AcquireResult{std::move(*winner), !inserted};
        }

        template <class IsRetiredFn>
        size_t EvictRetired(IsRetiredFn &&isRetired)
        {
            std::vector<ValueT> evicted;
            DestroyCallback     destroyCopy;
            {
                std::unique_lock lock(mutex);
                destroyCopy = destroyCallback;
                for (auto it = entries.begin(); it != entries.end();) {
                    RetireSet retire;
                    {
                        std::lock_guard<SpinLock> useLock(it->lastUseLock);
                        retire = it->lastUse.ToRetireSet();
                    }
                    if (isRetired(retire)) {
                        index.erase(&it->key);
                        usedCapacity = usedCapacity >= it->weight ? (usedCapacity - it->weight) : 0u;
                        evicted.push_back(std::move(it->value));
                        it = entries.erase(it);
                        ++evictions;
                    } else {
                        ++it;
                    }
                }
            }
            if (destroyCopy) {
                for (auto &val : evicted) {
                    destroyCopy(val);
                }
            }
            return evicted.size();
        }

        void Clear()
        {
            EntryList       removed;
            DestroyCallback destroyCopy;
            {
                std::unique_lock lock(mutex);
                destroyCopy = destroyCallback;
                index.clear();
                removed.swap(entries);
                usedCapacity = 0u;
            }
            if (destroyCopy) {
                for (auto &entry : removed) {
                    destroyCopy(entry.value);
                }
            }
            removed.clear();
        }

        void Reset()
        {
            EntryList       removed;
            DestroyCallback destroyCopy;
            {
                std::unique_lock lock(mutex);
                destroyCopy = destroyCallback;
                index.clear();
                removed.swap(entries);
                usedCapacity = 0u;
                hitCounter.store(0u, std::memory_order_relaxed);
                accessClock.store(0u, std::memory_order_relaxed);
                misses    = 0u;
                evictions = 0u;
            }
            if (destroyCopy) {
                for (auto &entry : removed) {
                    destroyCopy(entry.value);
                }
            }
            removed.clear();
        }

        Stats GetStats() const noexcept
        {
            std::shared_lock lock(mutex);
            return Stats{hitCounter.load(std::memory_order_relaxed), misses, evictions, entries.size(), usedCapacity, maxCapacity};
        }

    private:
        struct Entry {
            Entry(KeyT k, ValueT v, uint32_t w, uint64_t tick, SyncPoint usePoint)
                : key(std::move(k)), value(std::move(v)), weight(w), lastUsedTick(tick)
            {
                if (usePoint.IsValid()) {
                    lastUse.Record(usePoint.timeline, usePoint.value);
                }
            }

            KeyT                 key;
            ValueT               value;
            uint32_t             weight = 1u;
            std::atomic_uint64_t lastUsedTick{0u};
            mutable SpinLock     lastUseLock;
            ResourceLastUse      lastUse;
        };

        struct KeyPtrHash {
            size_t operator()(const KeyT *key) const noexcept
            {
                return KeyHashT{}(*key);
            }
        };

        struct KeyPtrEqual {
            bool operator()(const KeyT *a, const KeyT *b) const noexcept
            {
                return *a == *b;
            }
        };

        using EntryList = std::list<Entry>;

        template <class IsRetiredFn>
        bool EnsureHeadroom(uint32_t weight, IsRetiredFn &&isRetired)
        {
            {
                std::shared_lock lock(mutex);
                if (maxCapacity == 0u || weight > maxCapacity) {
                    return false;
                }
                if (usedCapacity + weight <= maxCapacity) {
                    return true;
                }
            }
            std::vector<ValueT> evicted;
            DestroyCallback     destroyCopy;
            bool                hasRoom = false;
            {
                std::unique_lock lock(mutex);
                destroyCopy = destroyCallback;
                EvictRetiredForWeightLocked(weight, isRetired, evicted);
                hasRoom = (maxCapacity > 0u && usedCapacity + weight <= maxCapacity);
            }
            if (destroyCopy) {
                for (auto &val : evicted) {
                    destroyCopy(val);
                }
            }
            return hasRoom;
        }

        template <class IsRetiredFn>
        void EvictRetiredForWeightLocked(uint32_t weight, IsRetiredFn &&isRetired, std::vector<ValueT> &evictedOut)
        {
            while (maxCapacity > 0u && usedCapacity + weight > maxCapacity) {
                auto     bestVictim = entries.end();
                uint64_t oldestTick = UINT64_MAX;
                for (auto it = entries.begin(); it != entries.end(); ++it) {
                    const uint64_t tick = it->lastUsedTick.load(std::memory_order_relaxed);
                    if (tick >= oldestTick) {
                        continue;
                    }
                    RetireSet retire;
                    {
                        std::lock_guard<SpinLock> useLock(it->lastUseLock);
                        retire = it->lastUse.ToRetireSet();
                    }
                    if (isRetired(retire)) {
                        oldestTick = tick;
                        bestVictim = it;
                    }
                }
                if (bestVictim == entries.end()) {
                    // Never evict an entry whose ResourceLastUse is still in flight on GPU.
                    break;
                }
                index.erase(&bestVictim->key);
                usedCapacity = usedCapacity >= bestVictim->weight ? (usedCapacity - bestVictim->weight) : 0u;
                evictedOut.push_back(std::move(bestVictim->value));
                entries.erase(bestVictim);
                ++evictions;
            }
        }

        mutable std::shared_mutex                                                             mutex;
        size_t                                                                                maxCapacity  = 8192u;
        size_t                                                                                usedCapacity = 0u;
        DestroyCallback                                                                       destroyCallback;
        EntryList                                                                             entries;
        std::unordered_map<const KeyT *, typename EntryList::iterator, KeyPtrHash, KeyPtrEqual> index;
        std::atomic_uint64_t                                                                  hitCounter{0u};
        std::atomic_uint64_t                                                                  accessClock{0u};
        uint64_t                                                                              misses    = 0u;
        uint64_t                                                                              evictions = 0u;
    };

} // namespace sky::aurora
