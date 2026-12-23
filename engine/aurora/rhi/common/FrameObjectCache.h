#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <aurora/rhi/PipelineState.h>
#include <common/GraphicsPipelineKey.h>

#include <cstdint>
#include <functional>
#include <string_view>
#include <list>
#include <mutex>
#include <tuple>
#include <unordered_map>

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
                std::lock_guard lock(mutex);
                if (const auto found = index.find(&key); found != index.end()) {
                    entries.splice(entries.begin(), entries, found->second);
                    ++hits;
                    return entries.front().value;
                }
            }
            // Compile outside the map lock so slow native PSO/render-pass builds never stall unrelated lookups.
            auto result = factory();
            if (auto *value = std::get_if<Value>(&result); value && capacity) {
                std::optional<Value> evicted;
                {
                    std::lock_guard lock(mutex);
                    if (const auto found = index.find(&key); found != index.end()) {
                        entries.splice(entries.begin(), entries, found->second);
                        ++hits;
                        return entries.front().value;
                    }
                    ++misses;
                    entries.push_front({std::move(key), *value});
                    index.emplace(&entries.front().key, entries.begin());
                    if (entries.size() > capacity) {
                        index.erase(&entries.back().key);
                        evicted.emplace(std::move(entries.back().value));
                        entries.pop_back();
                        ++evictions;
                    }
                }
                evicted.reset();
            }
            return result;
        }
        void Clear()
        {
            EntryList removed;
            {
                std::lock_guard lock(mutex);
                index.clear();
                removed.swap(entries);
            }
            removed.clear();
        }
        void Reset()
        {
            EntryList removed;
            {
                std::lock_guard lock(mutex);
                index.clear();
                removed.swap(entries);
                hits      = 0;
                misses    = 0;
                evictions = 0;
            }
            removed.clear();
        }
        Stats GetStats() const noexcept
        {
            std::lock_guard lock(mutex);
            return {hits, misses, evictions, entries.size()};
        }

    private:
        struct Entry {
            Key   key;
            Value value;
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
        mutable std::mutex                                                           mutex;
        EntryList                                                                    entries;
        std::unordered_map<const Key *, typename EntryList::iterator, KeyPtrHash, KeyPtrEqual> index;
        uint64_t                                                                     hits      = 0;
        uint64_t                                                                     misses    = 0;
        uint64_t                                                                     evictions = 0;
    };

    struct FramePipelineKey {
        FramePipelineKey(const RasterDraw           &source,
                         const AttachmentFormat     &format,
                         uint64_t                    epoch,
                         uint64_t                    scope             = 0,
                         uint32_t                    subpass           = 0,
                         bool                        useDescriptorHeap = false,
                         std::span<const BlendState> resolvedBlends    = {})
            : shader(source.shader)
        {
            valid = GraphicsPipelineKey::TryBuild(source, format, epoch, scope, subpass, key, useDescriptorHeap, resolvedBlends);
        }

        bool operator==(const FramePipelineKey &other) const noexcept
        {
            if (valid != other.valid) {
                return false;
            }
            return !valid || key == other.key;
        }

        // Retains the owning shader so pointer addresses cannot ABA-alias while cached.
        ShaderPtr           shader;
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
        ShaderPtr shader;
        uint64_t  epoch             = 0;
        bool      useDescriptorHeap = false;

        bool operator==(const FrameComputePipelineKey &other) const
        {
            return shader.Get() == other.shader.Get() && epoch == other.epoch && useDescriptorHeap == other.useDescriptorHeap;
        }
    };
    struct FrameComputePipelineKeyHash {
        size_t operator()(const FrameComputePipelineKey &key) const noexcept
        {
            const uint64_t mixed = detail::MixHash64(key.epoch, reinterpret_cast<uintptr_t>(key.shader.Get()));
            return static_cast<size_t>(detail::MixHash64(mixed, key.useDescriptorHeap ? 1ull : 0ull));
        }
    };
    using FrameComputePipelineCache = FrameObjectCache<FrameComputePipelineKey, CounterPtr<ComputePipeline>, FrameComputePipelineKeyHash>;
} // namespace sky::aurora
