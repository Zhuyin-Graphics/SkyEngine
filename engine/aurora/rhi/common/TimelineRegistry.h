#pragma once

#include <aurora/backend/BackendTypes.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace sky::aurora {

    // Device-level atomic timeline registry tracking allocated/completed/terminated per TimelineId.
    class TimelineRegistry final {
    public:
        TimelineRegistry() = default;
        ~TimelineRegistry();

        TimelineRegistry(const TimelineRegistry &)            = delete;
        TimelineRegistry &operator=(const TimelineRegistry &) = delete;

        TimelineId RegisterTimeline() noexcept;
        uint64_t   AllocateValue(TimelineId id) noexcept;
        uint64_t   AllocateTentative(TimelineId id) noexcept;
        void       CommitAllocated(TimelineId id, uint64_t value) noexcept;
        bool       TryRollbackAllocated(TimelineId id, uint64_t expectedValue) noexcept;
        uint64_t   GetAllocated(TimelineId id) const noexcept;
        uint64_t   GetCommitted(TimelineId id) const noexcept;
        uint64_t   GetCompleted(TimelineId id) const noexcept;
        bool       AdvanceCompleted(TimelineId id, uint64_t value) noexcept;
        void       MarkTerminated(TimelineId id) noexcept;
        bool       IsTerminated(TimelineId id) const noexcept;

        // Snapshots current committed values of all active non-terminated timelines (omits zeros).
        RetireSet CaptureRetireSet() const noexcept;
        bool      IsPointCompleted(SyncPoint point) const noexcept;
        bool      IsRetired(const RetireSet &retireSet) const noexcept;
        void      Reset() noexcept;

    private:
        static constexpr uint32_t kPageShift = 8u;
        static constexpr uint32_t kPageSize  = 1u << kPageShift;
        static constexpr uint32_t kPageMask  = kPageSize - 1u;
        static constexpr uint32_t kMaxPages  = 256u;

        struct Entry {
            std::atomic_uint64_t allocated{0u};
            std::atomic_uint64_t committed{0u};
            std::atomic_uint64_t completed{0u};
            std::atomic_bool     active{false};
            std::atomic_bool     terminated{false};
        };

        struct Page {
            std::array<Entry, kPageSize> entries{};
        };

        Entry       *GetEntry(TimelineId id) noexcept;
        const Entry *GetEntry(TimelineId id) const noexcept;

        std::array<std::atomic<Page *>, kMaxPages> pages{};
        mutable std::mutex                         registerMutex;
        std::atomic_uint32_t                       timelineCount{0u};
    };

    // Multi-timeline deferred retirement queue; releasers always execute strictly outside locks.
    class RetireQueue final {
    public:
        void   Enqueue(RetireSet retireSet, std::function<void()> releaser);
        size_t Reclaim(const TimelineRegistry &registry) noexcept;
        size_t DrainAll() noexcept;
        size_t PendingCount() const noexcept;

    private:
        struct Entry {
            RetireSet             retireSet;
            std::function<void()> releaser;
        };

        mutable std::mutex mutex;
        std::vector<Entry> entries;
    };

    struct UploadRoutingDecision {
        bool useCopyQueue    = false;
        bool needsQfot       = false;
        bool needsCrossQueue = false;
    };

    // Pure queue-selection decision separating hardware copy queue, policy, and batch constraints.
    UploadRoutingDecision DecideUploadQueue(API               api,
                                            UploadQueuePolicy policy,
                                            bool              isUMA,
                                            bool              hasPhysicalCopyQueue,
                                            QueueClass        preferredQueue,
                                            bool              hasImages,
                                            bool              anyPreserveContents) noexcept;

} // namespace sky::aurora
