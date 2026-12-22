#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>

#include <cstdint>
#include <vector>

namespace sky::aurora {

    constexpr bool RangesOverlap(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) noexcept
    {
        return a0 < b1 && b0 < a1;
    }

    constexpr bool SubrangesOverlap(const ImageSubRange &a, const ImageSubRange &b) noexcept
    {
        const bool mipOverlap = a.baseLevel < b.baseLevel + b.levels && b.baseLevel < a.baseLevel + a.levels;
        const bool lyrOverlap = a.baseLayer < b.baseLayer + b.layers && b.baseLayer < a.baseLayer + a.layers;
        return mipOverlap && lyrOverlap;
    }

    struct BufferHazardInterval {
        uint32_t buffer = 0;
        uint64_t begin  = 0;
        uint64_t end    = 0;

        bool operator==(const BufferHazardInterval &) const = default;
    };

    struct ImageHazardRange {
        uint32_t      image = 0;
        ImageSubRange range{};
    };

    // Sorted disjoint half-open span set helpers ([begin, end)).
    bool IntervalsOverlap(const std::vector<ImageContentSpan> &ranges, ImageContentSpan requested) noexcept;
    void InsertInterval(std::vector<ImageContentSpan> &ranges, ImageContentSpan added);
    void RemoveInterval(std::vector<ImageContentSpan> &ranges, ImageContentSpan written);
    bool CoversInterval(const std::vector<ImageContentSpan> &ranges, ImageContentSpan requested) noexcept;
    void CoalesceIntervals(std::vector<ImageContentSpan> &ranges);

    void CoalesceBufferContentRanges(std::vector<BufferContentRange> &ranges);

    void CoalesceBufferIntervals(std::vector<BufferHazardInterval> &intervals);
    bool BufferIntervalSetsOverlap(const std::vector<BufferHazardInterval> &a,
                                   const std::vector<BufferHazardInterval> &b) noexcept;

    void DeduplicateImageRanges(std::vector<ImageHazardRange> &ranges);
    bool ImageRangeSetsOverlap(const std::vector<ImageHazardRange> &a,
                               const std::vector<ImageHazardRange> &b) noexcept;

} // namespace sky::aurora
