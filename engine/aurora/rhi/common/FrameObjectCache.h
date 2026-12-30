#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/PipelineState.h>
#include <common/GraphicsPipelineKey.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>

namespace sky::aurora {
    namespace detail {
        inline uint64_t MixHash64(uint64_t seed, uint64_t value) noexcept
        {
            uint64_t z = value + 0x9e3779b97f4a7c15ull;
            z          = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z          = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            z ^= (z >> 31);
            return seed ^ (z + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2));
        }
    } // namespace detail

    template <class Key, class Value, class Hash = std::hash<Key>>
    class FrameObjectCache final {
    public:
        struct Stats {
            uint64_t hits      = 0;
            uint64_t misses    = 0;
            uint64_t evictions = 0;
            size_t   entries   = 0;
        };
        explicit FrameObjectCache(size_t capacity = 2048) : capacity(capacity)
        {
        }
        template <class Factory>
        std::variant<FrameError, Value> Acquire(Key key, Factory &&factory)
        {
            // Skip cache lookup/insertion for invalid keys (e.g., overflowed pipeline attribute limits).
            if constexpr (requires(const Key &k) { k.valid; }) {
                if (!key.valid) {
                    return factory();
                }
            }
            {
                std::shared_lock lock(mutex);
                if (const auto found = index.find(&key); found != index.end()) {
                    found->second->lastUsedTick.store(accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                    hitCounter.fetch_add(1u, std::memory_order_relaxed);
                    return found->second->value;
                }
            }
            // Compile outside the map lock so slow native PSO/render-pass builds never stall concurrent reads.
            auto result = factory();
            if (auto *value = std::get_if<Value>(&result); value && capacity) {
                std::optional<Value> evicted;
                std::optional<Value> winner;
                std::optional<Value> loser;
                {
                    std::unique_lock lock(mutex);
                    if (const auto found = index.find(&key); found != index.end()) {
                        found->second->lastUsedTick.store(accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
                        hitCounter.fetch_add(1u, std::memory_order_relaxed);
                        winner.emplace(found->second->value);
                        loser.emplace(std::move(*value));
                    } else {
                        ++misses;
                        const uint64_t tick = accessClock.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        entries.emplace_front(std::move(key), *value, tick);
                        index.emplace(&entries.front().key, entries.begin());
                        if (entries.size() > capacity) {
                            auto victim = entries.begin();
                            uint64_t minTick = victim->lastUsedTick.load(std::memory_order_relaxed);
                            for (auto it = std::next(victim); it != entries.end(); ++it) {
                                const uint64_t t = it->lastUsedTick.load(std::memory_order_relaxed);
                                if (t < minTick) {
                                    minTick = t;
                                    victim  = it;
                                }
                            }
                            index.erase(&victim->key);
                            evicted.emplace(std::move(victim->value));
                            entries.erase(victim);
                            ++evictions;
                        }
                    }
                }
                loser.reset();
                evicted.reset();
                if (winner) {
                    return std::move(*winner);
                }
            }
            return result;
        }
        template <class Pred>
        size_t EraseIf(Pred &&pred)
        {
            EntryList removed;
            size_t    erasedCount = 0;
            {
                std::unique_lock lock(mutex);
                for (auto it = entries.begin(); it != entries.end();) {
                    auto next = std::next(it);
                    if (pred(std::as_const(it->key), std::as_const(it->value))) {
                        index.erase(&it->key);
                        removed.splice(removed.end(), entries, it);
                        ++erasedCount;
                    }
                    it = next;
                }
                evictions += erasedCount;
            }
            // Destroy evicted values strictly outside the cache lock.
            removed.clear();
            return erasedCount;
        }
        void Clear()
        {
            EntryList removed;
            {
                std::unique_lock lock(mutex);
                index.clear();
                removed.swap(entries);
            }
            removed.clear();
        }
        void Reset()
        {
            EntryList removed;
            {
                std::unique_lock lock(mutex);
                index.clear();
                removed.swap(entries);
                hitCounter.store(0u, std::memory_order_relaxed);
                accessClock.store(0u, std::memory_order_relaxed);
                misses    = 0;
                evictions = 0;
            }
            removed.clear();
        }
        Stats GetStats() const noexcept
        {
            std::shared_lock lock(mutex);
            return {hitCounter.load(std::memory_order_relaxed), misses, evictions, entries.size()};
        }

    private:
        struct Entry {
            Entry(Key k, Value v, uint64_t tick) : key(std::move(k)), value(std::move(v)), lastUsedTick(tick)
            {
            }
            Key                  key;
            Value                value;
            std::atomic_uint64_t lastUsedTick{0};
        };
        struct KeyPtrHash {
            size_t operator()(const Key *key) const noexcept
            {
                return Hash{}(*key);
            }
        };
        struct KeyPtrEqual {
            bool operator()(const Key *a, const Key *b) const noexcept
            {
                return *a == *b;
            }
        };
        using EntryList = std::list<Entry>;
        const size_t                                                                 capacity;
        mutable std::shared_mutex                                                    mutex;
        EntryList                                                                    entries;
        std::unordered_map<const Key *, typename EntryList::iterator, KeyPtrHash, KeyPtrEqual> index;
        std::atomic_uint64_t                                                         hitCounter{0};
        std::atomic_uint64_t                                                         accessClock{0};
        uint64_t                                                                     misses    = 0;
        uint64_t                                                                     evictions = 0;
    };

    struct FramePipelineKey {
        FramePipelineKey(const RasterDraw           &source,
                         const AttachmentFormat     &format,
                         uint64_t                    scope          = 0,
                         uint32_t                    subpass        = 0,
                         std::span<const BlendState> resolvedBlends = {},
                         uint64_t                    shaderUid      = 0)
        {
            valid = GraphicsPipelineKey::TryBuild(source, format, scope, subpass, key, resolvedBlends, shaderUid);
        }

        bool operator==(const FramePipelineKey &other) const noexcept
        {
            if (valid != other.valid) {
                return false;
            }
            return !valid || key == other.key;
        }

        GraphicsPipelineKey key;
        bool                valid = false;
    };
    struct FramePipelineKeyHash {
        size_t operator()(const FramePipelineKey &entry) const noexcept
        {
            return static_cast<size_t>(entry.key.hash);
        }
    };
    using FramePipelineCache = FrameObjectCache<FramePipelineKey, CounterPtr<GraphicsPipeline>, FramePipelineKeyHash>;

    struct FrameComputePipelineKey {
        ShaderHandle shader;
        uint64_t     shaderUid = 0;

        bool operator==(const FrameComputePipelineKey &other) const = default;
    };
    struct FrameComputePipelineKeyHash {
        size_t operator()(const FrameComputePipelineKey &key) const noexcept
        {
            uint64_t h =
                detail::MixHash64(14695981039346656037ull, (static_cast<uint64_t>(key.shader.generation) << 32u) | key.shader.index);
            h = detail::MixHash64(h, key.shaderUid);
            return static_cast<size_t>(h);
        }
    };
    using FrameComputePipelineCache = FrameObjectCache<FrameComputePipelineKey, CounterPtr<ComputePipeline>, FrameComputePipelineKeyHash>;
} // namespace sky::aurora
