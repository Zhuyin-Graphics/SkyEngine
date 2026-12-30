#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>

namespace sky::aurora {

    struct TimelineRingAllocation {
        uint64_t offset    = 0;
        uint64_t size      = 0;
        uint64_t endOffset = 0;
    };

    // Pure-CPU aligned bump ring with FIFO timeline-ticket reclamation.
    class TimelineRingAllocator final {
    public:
        void Init(uint64_t capacityBytes) noexcept
        {
            capacity       = capacityBytes;
            head           = 0u;
            tail           = 0u;
            full           = false;
            highWaterBytes = 0u;
            pending.clear();
        }

        void Reset() noexcept
        {
            head           = 0u;
            tail           = 0u;
            full           = false;
            highWaterBytes = 0u;
            pending.clear();
        }

        [[nodiscard]] bool TryAllocate(uint64_t size, uint64_t alignment, TimelineRingAllocation &out) noexcept
        {
            if (capacity == 0u || size == 0u || size > capacity || alignment == 0u || (alignment & (alignment - 1u)) != 0u || full) {
                return false;
            }

            const uint64_t rem = head & (alignment - 1u);
            const uint64_t pad = (rem == 0u) ? 0u : (alignment - rem);

            uint64_t offset    = 0u;
            uint64_t endOffset = 0u;
            if (head >= tail) {
                const uint64_t tailRoom = capacity - head;
                if (pad <= tailRoom && size <= tailRoom - pad) {
                    offset    = head + pad;
                    endOffset = offset + size;
                } else if (size <= tail) {
                    offset    = 0u;
                    endOffset = size;
                } else {
                    return false;
                }
            } else {
                const uint64_t gap = tail - head;
                if (pad <= gap && size <= gap - pad) {
                    offset    = head + pad;
                    endOffset = offset + size;
                } else {
                    return false;
                }
            }

            head = endOffset;
            if (head == tail) {
                full = true;
            }
            const uint64_t used = UsedBytes();
            if (used > highWaterBytes) {
                highWaterBytes = used;
            }
            out.offset    = offset;
            out.size      = size;
            out.endOffset = endOffset;
            return true;
        }

        void Commit(uint64_t endOffset, uint64_t ticket) noexcept
        {
            if (endOffset > capacity) {
                return;
            }
            // Coalesce consecutive non-wrapping commits on the same ticket to bound deque length.
            if (!pending.empty() && pending.back().ticket == ticket && endOffset >= pending.back().endOffset) {
                pending.back().endOffset = endOffset;
                return;
            }
            pending.push_back(PendingEntry{endOffset, ticket});
        }

        void Reclaim(uint64_t completedTicket) noexcept
        {
            while (!pending.empty() && pending.front().ticket <= completedTicket) {
                tail = pending.front().endOffset;
                pending.pop_front();
                full = false;
            }
            if (pending.empty() && head == tail && !full) {
                head = 0u;
                tail = 0u;
            }
        }

        [[nodiscard]] uint64_t Capacity() const noexcept
        {
            return capacity;
        }

        [[nodiscard]] uint64_t UsedBytes() const noexcept
        {
            if (full) {
                return capacity;
            }
            return head >= tail ? (head - tail) : ((capacity - tail) + head);
        }

        [[nodiscard]] uint64_t HighWaterBytes() const noexcept
        {
            return highWaterBytes;
        }

        [[nodiscard]] bool Empty() const noexcept
        {
            return head == tail && !full;
        }

    private:
        struct PendingEntry {
            uint64_t endOffset = 0;
            uint64_t ticket    = 0;
        };

        uint64_t                 capacity       = 0;
        uint64_t                 head           = 0;
        uint64_t                 tail           = 0;
        bool                     full           = false;
        uint64_t                 highWaterBytes = 0;
        std::deque<PendingEntry> pending;
    };

} // namespace sky::aurora
