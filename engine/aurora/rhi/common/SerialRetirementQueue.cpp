#include <common/SerialRetirementQueue.h>

#include <algorithm>
#include <tuple>

namespace sky::aurora {

    void SerialRetirementQueue::Enqueue(uint64_t retireAfterSerial, std::function<void()> releaser)
    {
        if (!releaser)
            return;
        std::lock_guard lock(mutex);
        entries.push_back(Entry{retireAfterSerial, nextOrder++, std::move(releaser)});
    }

    uint32_t SerialRetirementQueue::Reclaim(uint64_t completedSerial)
    {
        std::vector<Entry> ready;
        {
            std::lock_guard lock(mutex);
            if (entries.empty())
                return 0;
            std::vector<Entry> remaining;
            remaining.reserve(entries.size());
            for (auto &entry : entries) {
                if (entry.retireAfterSerial <= completedSerial)
                    ready.push_back(std::move(entry));
                else
                    remaining.push_back(std::move(entry));
            }
            entries.swap(remaining);
        }
        std::sort(ready.begin(), ready.end(), [](const Entry &a, const Entry &b) {
            return std::tie(a.retireAfterSerial, a.order) < std::tie(b.retireAfterSerial, b.order);
        });
        for (auto &entry : ready)
            if (entry.releaser)
                entry.releaser();
        if (!ready.empty()) {
            std::lock_guard lock(mutex);
            totalReclaimed += ready.size();
        }
        return static_cast<uint32_t>(ready.size());
    }

    uint32_t SerialRetirementQueue::FlushAll()
    {
        std::vector<Entry> all;
        {
            std::lock_guard lock(mutex);
            all.swap(entries);
        }
        std::sort(all.begin(), all.end(), [](const Entry &a, const Entry &b) {
            return std::tie(a.retireAfterSerial, a.order) < std::tie(b.retireAfterSerial, b.order);
        });
        for (auto &entry : all)
            if (entry.releaser)
                entry.releaser();
        if (!all.empty()) {
            std::lock_guard lock(mutex);
            totalReclaimed += all.size();
        }
        return static_cast<uint32_t>(all.size());
    }

    size_t SerialRetirementQueue::PendingCount() const noexcept
    {
        std::lock_guard lock(mutex);
        return entries.size();
    }

    uint64_t SerialRetirementQueue::TotalReclaimed() const noexcept
    {
        std::lock_guard lock(mutex);
        return totalReclaimed;
    }

} // namespace sky::aurora
