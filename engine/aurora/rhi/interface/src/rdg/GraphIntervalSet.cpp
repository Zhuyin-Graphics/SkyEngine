#include <aurora/rdg/GraphIntervalSet.h>

#include <algorithm>
#include <tuple>

namespace sky::aurora {

    bool IntervalsOverlap(const std::vector<ImageContentSpan> &ranges, ImageContentSpan requested) noexcept
    {
        const auto found = std::lower_bound(
            ranges.begin(), ranges.end(), requested.begin, [](ImageContentSpan range, uint64_t begin) { return range.end <= begin; });
        return found != ranges.end() && found->begin < requested.end;
    }

    void InsertInterval(std::vector<ImageContentSpan> &ranges, ImageContentSpan added)
    {
        auto first = std::lower_bound(
            ranges.begin(), ranges.end(), added.begin, [](ImageContentSpan range, uint64_t begin) { return range.end < begin; });
        auto last = first;
        while (last != ranges.end() && last->begin <= added.end) {
            added.begin = std::min(added.begin, last->begin);
            added.end   = std::max(added.end, last->end);
            ++last;
        }
        ranges.insert(ranges.erase(first, last), added);
    }

    void RemoveInterval(std::vector<ImageContentSpan> &ranges, ImageContentSpan written)
    {
        auto first = std::lower_bound(
            ranges.begin(), ranges.end(), written.begin, [](ImageContentSpan range, uint64_t begin) { return range.end <= begin; });
        auto last = first;
        while (last != ranges.end() && last->begin < written.end)
            ++last;
        if (first == last)
            return;
        const auto begin    = first->begin;
        const auto end      = (last - 1)->end;
        auto       position = ranges.erase(first, last);
        if (end > written.end)
            position = ranges.insert(position, {written.end, end});
        if (begin < written.begin)
            ranges.insert(position, {begin, written.begin});
    }

    bool CoversInterval(const std::vector<ImageContentSpan> &ranges, ImageContentSpan requested) noexcept
    {
        const auto found = std::lower_bound(
            ranges.begin(), ranges.end(), requested.begin, [](ImageContentSpan range, uint64_t begin) { return range.end <= begin; });
        return found != ranges.end() && found->begin <= requested.begin && found->end >= requested.end;
    }

    void CoalesceIntervals(std::vector<ImageContentSpan> &ranges)
    {
        if (ranges.size() <= 1)
            return;
        std::sort(ranges.begin(), ranges.end(), [](ImageContentSpan a, ImageContentSpan b) {
            return std::tie(a.begin, a.end) < std::tie(b.begin, b.end);
        });
        size_t merged = 0;
        for (const auto range : ranges) {
            if (merged && ranges[merged - 1].end >= range.begin)
                ranges[merged - 1].end = std::max(ranges[merged - 1].end, range.end);
            else
                ranges[merged++] = range;
        }
        ranges.resize(merged);
    }

    void CoalesceBufferContentRanges(std::vector<BufferContentRange> &ranges)
    {
        if (ranges.size() <= 1)
            return;
        std::sort(ranges.begin(), ranges.end(), [](const BufferContentRange &a, const BufferContentRange &b) {
            return std::tie(a.offset, a.size) < std::tie(b.offset, b.size);
        });
        size_t merged = 0;
        for (const auto range : ranges) {
            if (merged && ranges[merged - 1].offset + ranges[merged - 1].size >= range.offset) {
                auto &previous = ranges[merged - 1];
                previous.size  = std::max(previous.offset + previous.size, range.offset + range.size) - previous.offset;
            } else {
                ranges[merged++] = range;
            }
        }
        ranges.resize(merged);
    }

    void CoalesceBufferIntervals(std::vector<BufferHazardInterval> &intervals)
    {
        if (intervals.size() <= 1)
            return;
        std::sort(intervals.begin(), intervals.end(), [](const BufferHazardInterval &a, const BufferHazardInterval &b) {
            return a.buffer != b.buffer ? a.buffer < b.buffer : (a.begin != b.begin ? a.begin < b.begin : a.end < b.end);
        });
        size_t out = 0;
        for (const auto &iv : intervals) {
            if (out > 0 && intervals[out - 1].buffer == iv.buffer && intervals[out - 1].end >= iv.begin)
                intervals[out - 1].end = std::max(intervals[out - 1].end, iv.end);
            else
                intervals[out++] = iv;
        }
        intervals.resize(out);
    }

    bool BufferIntervalSetsOverlap(const std::vector<BufferHazardInterval> &a,
                                   const std::vector<BufferHazardInterval> &b) noexcept
    {
        if (a.empty() || b.empty())
            return false;
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            if (a[i].buffer < b[j].buffer)
                ++i;
            else if (b[j].buffer < a[i].buffer)
                ++j;
            else if (a[i].end <= b[j].begin)
                ++i;
            else if (b[j].end <= a[i].begin)
                ++j;
            else
                return true;
        }
        return false;
    }

    void DeduplicateImageRanges(std::vector<ImageHazardRange> &ranges)
    {
        if (ranges.size() <= 1)
            return;
        std::sort(ranges.begin(), ranges.end(), [](const ImageHazardRange &a, const ImageHazardRange &b) {
            return std::tie(a.image, a.range.baseLayer, a.range.layers, a.range.baseLevel, a.range.levels) <
                   std::tie(b.image, b.range.baseLayer, b.range.layers, b.range.baseLevel, b.range.levels);
        });
        ranges.erase(std::unique(ranges.begin(), ranges.end(),
                                 [](const ImageHazardRange &a, const ImageHazardRange &b) {
                                     return a.image == b.image && a.range.baseLayer == b.range.baseLayer &&
                                            a.range.layers == b.range.layers && a.range.baseLevel == b.range.baseLevel &&
                                            a.range.levels == b.range.levels;
                                 }),
                     ranges.end());
    }

    bool ImageRangeSetsOverlap(const std::vector<ImageHazardRange> &a,
                               const std::vector<ImageHazardRange> &b) noexcept
    {
        if (a.empty() || b.empty())
            return false;
        size_t i = 0;
        size_t j = 0;
        while (i < a.size() && j < b.size()) {
            if (a[i].image < b[j].image) {
                ++i;
            } else if (b[j].image < a[i].image) {
                ++j;
            } else {
                const uint32_t img  = a[i].image;
                size_t         iEnd = i + 1;
                while (iEnd < a.size() && a[iEnd].image == img)
                    ++iEnd;
                size_t jEnd = j + 1;
                while (jEnd < b.size() && b[jEnd].image == img)
                    ++jEnd;
                for (size_t ia = i; ia < iEnd; ++ia)
                    for (size_t jb = j; jb < jEnd; ++jb)
                        if (SubrangesOverlap(a[ia].range, b[jb].range))
                            return true;
                i = iEnd;
                j = jEnd;
            }
        }
        return false;
    }

} // namespace sky::aurora
