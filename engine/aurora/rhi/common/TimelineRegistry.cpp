#include <common/TimelineRegistry.h>

#include <utility>

namespace sky::aurora {

    TimelineRegistry::~TimelineRegistry()
    {
        for (auto &pagePtr : pages) {
            Page *page = pagePtr.exchange(nullptr, std::memory_order_acq_rel);
            delete page;
        }
    }

    TimelineRegistry::Entry *TimelineRegistry::GetEntry(TimelineId id) noexcept
    {
        const uint32_t count = timelineCount.load(std::memory_order_acquire);
        if (id == INVALID_TIMELINE_ID || static_cast<uint32_t>(id) >= count) {
            return nullptr;
        }
        Page *page = pages[static_cast<uint32_t>(id) >> kPageShift].load(std::memory_order_acquire);
        return page ? &page->entries[static_cast<uint32_t>(id) & kPageMask] : nullptr;
    }

    const TimelineRegistry::Entry *TimelineRegistry::GetEntry(TimelineId id) const noexcept
    {
        const uint32_t count = timelineCount.load(std::memory_order_acquire);
        if (id == INVALID_TIMELINE_ID || static_cast<uint32_t>(id) >= count) {
            return nullptr;
        }
        const Page *page = pages[static_cast<uint32_t>(id) >> kPageShift].load(std::memory_order_acquire);
        return page ? &page->entries[static_cast<uint32_t>(id) & kPageMask] : nullptr;
    }

    TimelineId TimelineRegistry::RegisterTimeline() noexcept
    {
        std::lock_guard lock(registerMutex);
        const uint32_t  id = timelineCount.load(std::memory_order_relaxed);
        if (id >= static_cast<uint32_t>(INVALID_TIMELINE_ID)) {
            return INVALID_TIMELINE_ID;
        }
        const uint32_t pageIdx = id >> kPageShift;
        Page          *page    = pages[pageIdx].load(std::memory_order_acquire);
        if (!page) {
            page = new Page();
            pages[pageIdx].store(page, std::memory_order_release);
        }
        Entry &entry = page->entries[id & kPageMask];
        entry.allocated.store(0u, std::memory_order_relaxed);
        entry.committed.store(0u, std::memory_order_relaxed);
        entry.completed.store(0u, std::memory_order_relaxed);
        entry.terminated.store(false, std::memory_order_relaxed);
        entry.active.store(true, std::memory_order_release);
        timelineCount.store(id + 1u, std::memory_order_release);
        return static_cast<TimelineId>(id);
    }

    uint64_t TimelineRegistry::AllocateValue(TimelineId id) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry || entry->terminated.load(std::memory_order_acquire)) {
            return 0u;
        }
        const uint64_t value = entry->allocated.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        CommitAllocated(id, value);
        return value;
    }

    uint64_t TimelineRegistry::AllocateTentative(TimelineId id) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry || entry->terminated.load(std::memory_order_acquire)) {
            return 0u;
        }
        return entry->allocated.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    }

    void TimelineRegistry::CommitAllocated(TimelineId id, uint64_t value) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry || value == 0u) {
            return;
        }
        uint64_t current = entry->committed.load(std::memory_order_acquire);
        while (value > current) {
            if (entry->committed.compare_exchange_weak(current, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    bool TimelineRegistry::TryRollbackAllocated(TimelineId id, uint64_t expectedValue) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry || expectedValue == 0u) {
            return false;
        }
        if (entry->completed.load(std::memory_order_acquire) >= expectedValue ||
            entry->committed.load(std::memory_order_acquire) >= expectedValue) {
            return false;
        }
        uint64_t expected = expectedValue;
        return entry->allocated.compare_exchange_strong(expected, expectedValue - 1u, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    uint64_t TimelineRegistry::GetAllocated(TimelineId id) const noexcept
    {
        const Entry *entry = GetEntry(id);
        return entry ? entry->allocated.load(std::memory_order_acquire) : 0u;
    }

    uint64_t TimelineRegistry::GetCommitted(TimelineId id) const noexcept
    {
        const Entry *entry = GetEntry(id);
        return entry ? entry->committed.load(std::memory_order_acquire) : 0u;
    }

    uint64_t TimelineRegistry::GetCompleted(TimelineId id) const noexcept
    {
        const Entry *entry = GetEntry(id);
        return entry ? entry->completed.load(std::memory_order_acquire) : 0u;
    }

    bool TimelineRegistry::AdvanceCompleted(TimelineId id, uint64_t value) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry || value == 0u) {
            return false;
        }
        uint64_t current = entry->completed.load(std::memory_order_acquire);
        while (value > current) {
            if (entry->completed.compare_exchange_weak(current, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    void TimelineRegistry::MarkTerminated(TimelineId id) noexcept
    {
        Entry *entry = GetEntry(id);
        if (!entry) {
            return;
        }
        const uint64_t committedVal = entry->committed.load(std::memory_order_acquire);
        const uint64_t allocatedVal = entry->allocated.load(std::memory_order_acquire);
        const uint64_t target       = committedVal > allocatedVal ? committedVal : allocatedVal;
        if (target > 0u) {
            (void)AdvanceCompleted(id, target);
        }
        entry->terminated.store(true, std::memory_order_release);
        entry->active.store(false, std::memory_order_release);
    }

    bool TimelineRegistry::IsTerminated(TimelineId id) const noexcept
    {
        const Entry *entry = GetEntry(id);
        return !entry || entry->terminated.load(std::memory_order_acquire);
    }

    RetireSet TimelineRegistry::CaptureRetireSet() const noexcept
    {
        RetireSet      result;
        const uint32_t count = timelineCount.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < count; ++i) {
            const Entry *entry = GetEntry(static_cast<TimelineId>(i));
            if (!entry || !entry->active.load(std::memory_order_acquire) || entry->terminated.load(std::memory_order_acquire)) {
                continue;
            }
            const uint64_t comm = entry->committed.load(std::memory_order_acquire);
            if (comm != 0u) {
                result.points.push_back(SyncPoint{static_cast<TimelineId>(i), comm});
            }
        }
        return result;
    }

    bool TimelineRegistry::IsPointCompleted(SyncPoint point) const noexcept
    {
        if (!point.IsValid()) {
            return true;
        }
        const Entry *entry = GetEntry(point.timeline);
        if (!entry || entry->terminated.load(std::memory_order_acquire)) {
            return true;
        }
        return entry->completed.load(std::memory_order_acquire) >= point.value;
    }

    bool TimelineRegistry::IsRetired(const RetireSet &retireSet) const noexcept
    {
        for (const auto &point : retireSet.points) {
            if (!IsPointCompleted(point)) {
                return false;
            }
        }
        return true;
    }

    void TimelineRegistry::Reset() noexcept
    {
        std::lock_guard lock(registerMutex);
        const uint32_t  count = timelineCount.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < count; ++i) {
            Page *page = pages[i >> kPageShift].load(std::memory_order_acquire);
            if (!page) {
                continue;
            }
            Entry &entry = page->entries[i & kPageMask];
            entry.allocated.store(0u, std::memory_order_relaxed);
            entry.committed.store(0u, std::memory_order_relaxed);
            entry.completed.store(0u, std::memory_order_relaxed);
            entry.terminated.store(false, std::memory_order_relaxed);
            entry.active.store(false, std::memory_order_relaxed);
        }
        timelineCount.store(0u, std::memory_order_release);
    }

    void RetireQueue::Enqueue(RetireSet retireSet, std::function<void()> releaser)
    {
        if (!releaser) {
            return;
        }
        std::lock_guard lock(mutex);
        entries.push_back(Entry{std::move(retireSet), std::move(releaser)});
    }

    size_t RetireQueue::Reclaim(const TimelineRegistry &registry) noexcept
    {
        std::vector<std::function<void()>> ready;
        {
            std::lock_guard lock(mutex);
            if (entries.empty()) {
                return 0u;
            }
            std::vector<Entry> remaining;
            remaining.reserve(entries.size());
            for (auto &entry : entries) {
                if (registry.IsRetired(entry.retireSet)) {
                    ready.push_back(std::move(entry.releaser));
                } else {
                    remaining.push_back(std::move(entry));
                }
            }
            entries.swap(remaining);
        }
        for (auto &releaser : ready) {
            if (releaser) {
                releaser();
            }
        }
        return ready.size();
    }

    size_t RetireQueue::DrainAll() noexcept
    {
        std::vector<Entry> drained;
        {
            std::lock_guard lock(mutex);
            drained.swap(entries);
        }
        for (auto &entry : drained) {
            if (entry.releaser) {
                entry.releaser();
            }
        }
        return drained.size();
    }

    size_t RetireQueue::PendingCount() const noexcept
    {
        std::lock_guard lock(mutex);
        return entries.size();
    }

    UploadRoutingDecision DecideUploadQueue(API               api,
                                            UploadQueuePolicy policy,
                                            bool              isUMA,
                                            bool              hasPhysicalCopyQueue,
                                            QueueClass        preferredQueue,
                                            bool              hasImages,
                                            bool              anyPreserveContents) noexcept
    {
        UploadRoutingDecision out{};
        if (!hasPhysicalCopyQueue || policy == UploadQueuePolicy::FORCE_GRAPHICS || preferredQueue == QueueClass::GRAPHICS) {
            return out;
        }
        if (policy == UploadQueuePolicy::AUTO && (isUMA || preferredQueue != QueueClass::TRANSFER)) {
            return out;
        }
        if (api == API::METAL) {
            return out;
        }
        if (api == API::VULKAN && anyPreserveContents) {
            return out;
        }
        if (api == API::DX12 && hasImages) {
            return out;
        }
        out.useCopyQueue    = true;
        out.needsCrossQueue = true;
        out.needsQfot       = (api == API::VULKAN);
        return out;
    }

} // namespace sky::aurora
