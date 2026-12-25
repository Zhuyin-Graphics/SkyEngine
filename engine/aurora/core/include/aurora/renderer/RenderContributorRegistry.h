#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <core/environment/Singleton.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace sky::aurora {

    // Host-reserved slots; external contributors acquire indices dynamically via RenderContributorRegistry.
    namespace BuiltinRenderFeatureIndex {
        inline constexpr uint32_t RUNTIME_SCENE             = 0;
        inline constexpr uint32_t EDITOR_UI                 = 0;
        inline constexpr uint32_t EDITOR_SCENE              = 1;
        inline constexpr uint32_t FIRST_DYNAMIC_CONTRIBUTOR = 16;
    } // namespace BuiltinRenderFeatureIndex

    // Process-wide dynamic feature-ID allocator for external scene contributors.
    // Re-acquiring the same key preserves its slot index and monotonically increments generation.
    class RenderContributorRegistry : public Singleton<RenderContributorRegistry> {
        friend class Singleton<RenderContributorRegistry>;

    public:
        RenderFeatureId AcquireFeatureId(std::string_view key)
        {
            if (key.empty()) {
                return {};
            }
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = entries.find(key); it != entries.end()) {
                if (it->second.generation == std::numeric_limits<uint32_t>::max()) {
                    return {};
                }
                ++it->second.generation;
                return {it->second.index, it->second.generation};
            }
            if (nextIndex == std::numeric_limits<uint32_t>::max()) {
                return {};
            }
            const uint32_t index = nextIndex++;
            entries.emplace(std::string(key), Entry{index, 1u});
            return {index, 1u};
        }

        std::optional<uint32_t> FindFeatureIndex(std::string_view key) const
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (const auto it = entries.find(key); it != entries.end()) {
                return it->second.index;
            }
            return std::nullopt;
        }

        uint32_t Count() const
        {
            std::lock_guard<std::mutex> lock(mutex);
            return static_cast<uint32_t>(entries.size());
        }

    private:
        RenderContributorRegistry() = default;

        struct Entry {
            uint32_t index      = 0;
            uint32_t generation = 0;
        };

        mutable std::mutex                        mutex;
        std::map<std::string, Entry, std::less<>> entries;
        uint32_t                                  nextIndex = BuiltinRenderFeatureIndex::FIRST_DYNAMIC_CONTRIBUTOR;
    };

} // namespace sky::aurora
