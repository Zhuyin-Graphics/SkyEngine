//
// Shared coalescing free-range list for D3D12 descriptor heaps and allocators.
//

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace sky::aurora {

    class D3D12FreeRangeList {
    public:
        struct Range {
            uint32_t first = 0;
            uint32_t count = 0;
        };

        void Reset(uint32_t first, uint32_t count)
        {
            freeList.clear();
            if (count > 0) {
                freeList.push_back({first, count});
            }
        }

        bool Allocate(uint32_t count, uint32_t &outFirst)
        {
            if (count == 0) {
                outFirst = 0;
                return true;
            }
            for (auto it = freeList.begin(); it != freeList.end(); ++it) {
                if (it->count >= count) {
                    outFirst = it->first;
                    it->first += count;
                    it->count -= count;
                    if (it->count == 0) {
                        freeList.erase(it);
                    }
                    return true;
                }
            }
            return false;
        }

        void Free(uint32_t first, uint32_t count)
        {
            if (count == 0) {
                return;
            }
            freeList.push_back({first, count});
            std::sort(freeList.begin(), freeList.end(), [](const Range &a, const Range &b) { return a.first < b.first; });

            std::vector<Range> merged;
            merged.reserve(freeList.size());
            for (const auto &range : freeList) {
                if (!merged.empty() && merged.back().first + merged.back().count == range.first) {
                    merged.back().count += range.count;
                } else {
                    merged.push_back(range);
                }
            }
            freeList = std::move(merged);
        }

    private:
        std::vector<Range> freeList;
    };

} // namespace sky::aurora
