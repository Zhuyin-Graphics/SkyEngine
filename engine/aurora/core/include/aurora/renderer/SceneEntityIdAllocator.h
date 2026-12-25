#pragma once

#include <aurora/renderer/RendererTypes.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace sky::aurora {

    // Allocates dense, collision-free RenderEntityIds shared by all entity producers targeting one SceneId.
    class SceneEntityIdAllocator {
    public:
        std::optional<RenderEntityId> Allocate()
        {
            while (!freeIndices.empty()) {
                const uint32_t index = freeIndices.back();
                freeIndices.pop_back();
                if (index < entries.size() && !entries[index].alive && entries[index].generation < std::numeric_limits<uint32_t>::max()) {
                    entries[index].alive = true;
                    ++entries[index].generation;
                    return RenderEntityId{index, entries[index].generation};
                }
            }
            if (entries.size() >= std::numeric_limits<uint32_t>::max()) {
                return std::nullopt;
            }
            const uint32_t index = static_cast<uint32_t>(entries.size());
            entries.push_back({1u, true});
            return RenderEntityId{index, 1u};
        }

        void Release(RenderEntityId id)
        {
            if (id.index >= entries.size()) {
                return;
            }
            auto &entry = entries[id.index];
            if (!entry.alive || entry.generation != id.generation) {
                return;
            }
            entry.alive = false;
            if (entry.generation < std::numeric_limits<uint32_t>::max()) {
                freeIndices.push_back(id.index);
            }
        }

        void Reset()
        {
            entries.clear();
            freeIndices.clear();
        }

    private:
        struct Entry {
            uint32_t generation = 0;
            bool     alive      = false;
        };

        std::vector<Entry>    entries;
        std::vector<uint32_t> freeIndices;
    };

} // namespace sky::aurora
