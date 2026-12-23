#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace sky::aurora {

    // Deterministic GPU-serial-ordered deferred release queue; callbacks execute outside the internal lock.
    class SerialRetirementQueue final {
    public:
        SerialRetirementQueue()  = default;
        ~SerialRetirementQueue() = default;

        SerialRetirementQueue(const SerialRetirementQueue &)            = delete;
        SerialRetirementQueue &operator=(const SerialRetirementQueue &) = delete;

        void     Enqueue(uint64_t retireAfterSerial, std::function<void()> releaser);
        uint32_t Reclaim(uint64_t completedSerial);
        uint32_t FlushAll();
        size_t   PendingCount() const noexcept;
        uint64_t TotalReclaimed() const noexcept;

    private:
        struct Entry {
            uint64_t              retireAfterSerial = 0;
            uint64_t              order             = 0;
            std::function<void()> releaser;
        };

        mutable std::mutex mutex;
        std::vector<Entry> entries;
        uint64_t           nextOrder      = 0;
        uint64_t           totalReclaimed = 0;
    };

} // namespace sky::aurora
