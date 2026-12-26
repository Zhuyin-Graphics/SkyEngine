#pragma once

#include <aurora/backend/BackendTypes.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Lock-free-lookup paged generational handle table; pages stay pinned until destruction.
    template <class Tag, class Payload>
    class PagedHandleTable final {
    public:
        static constexpr uint32_t kPageShift  = 10u;
        static constexpr uint32_t kPageSize   = 1u << kPageShift;
        static constexpr uint32_t kPageMask   = kPageSize - 1u;
        static constexpr uint32_t kMaxPages   = 1024u;
        static constexpr uint32_t kMaxEntries = kPageSize * kMaxPages;

        PagedHandleTable() = default;
        ~PagedHandleTable()
        {
            for (auto &pagePtr : pages) {
                Page *page = pagePtr.exchange(nullptr, std::memory_order_acq_rel);
                delete page;
            }
        }

        PagedHandleTable(const PagedHandleTable &)            = delete;
        PagedHandleTable &operator=(const PagedHandleTable &) = delete;

        BackendHandle<Tag> Allocate(Payload payload)
        {
            auto node = std::make_shared<Payload>(std::move(payload));
            return AllocateShared(std::move(node));
        }

        BackendHandle<Tag> AllocateShared(std::shared_ptr<Payload> node)
        {
            std::lock_guard lock(allocMutex);
            uint32_t        index = UINT32_MAX;
            if (!freeList.empty()) {
                index = freeList.back();
                freeList.pop_back();
            } else {
                if (nextIndex >= kMaxEntries) {
                    return {};
                }
                index = nextIndex++;
            }
            const uint32_t pageIdx = index >> kPageShift;
            Page          *page    = pages[pageIdx].load(std::memory_order_acquire);
            if (!page) {
                page = new Page();
                pages[pageIdx].store(page, std::memory_order_release);
            }
            Slot &slot = page->slots[index & kPageMask];
            while ((slot.control.load(std::memory_order_acquire) & kReaderMask) != 0u) {
                std::this_thread::yield();
            }
            const uint32_t gen = static_cast<uint32_t>(slot.control.load(std::memory_order_relaxed) & kGenMask);
            slot.payload       = std::move(node);
            slot.control.store(kAliveBit | static_cast<uint64_t>(gen), std::memory_order_release);
            aliveCount.fetch_add(1u, std::memory_order_relaxed);
            return BackendHandle<Tag>{index, gen};
        }

        // Lock-free lookup returning an owning shared_ptr safe to read across concurrent destroys.
        std::shared_ptr<Payload> Lookup(BackendHandle<Tag> handle) const noexcept
        {
            if (!handle.IsValid()) {
                return {};
            }
            const uint32_t pageIdx = handle.index >> kPageShift;
            if (pageIdx >= kMaxPages) {
                return {};
            }
            Page *page = pages[pageIdx].load(std::memory_order_acquire);
            if (!page) {
                return {};
            }
            Slot    &slot = page->slots[handle.index & kPageMask];
            uint64_t cur  = slot.control.load(std::memory_order_acquire);
            for (;;) {
                if ((cur & kAliveBit) == 0u || static_cast<uint32_t>(cur & kGenMask) != handle.generation) {
                    return {};
                }
                if (slot.control.compare_exchange_weak(cur, cur + kReaderOne, std::memory_order_acquire, std::memory_order_acquire)) {
                    break;
                }
            }
            std::shared_ptr<Payload> result = slot.payload;
            slot.control.fetch_sub(kReaderOne, std::memory_order_release);
            return result;
        }

        std::shared_ptr<Payload> Take(BackendHandle<Tag> handle) noexcept
        {
            return TakeIf(handle, [](const Payload &) noexcept { return true; });
        }

        // Conditionally removes the handle; rejectedOut is set true when found but rejected by predicate.
        template <class Pred>
        std::shared_ptr<Payload> TakeIf(BackendHandle<Tag> handle, Pred &&predicate, bool *rejectedOut = nullptr) noexcept
        {
            if (rejectedOut) {
                *rejectedOut = false;
            }
            if (!handle.IsValid()) {
                return {};
            }
            const uint32_t pageIdx = handle.index >> kPageShift;
            if (pageIdx >= kMaxPages) {
                return {};
            }
            std::lock_guard lock(allocMutex);
            Page           *page = pages[pageIdx].load(std::memory_order_acquire);
            if (!page || handle.index >= nextIndex) {
                return {};
            }
            Slot          &slot = page->slots[handle.index & kPageMask];
            const uint64_t cur  = slot.control.load(std::memory_order_acquire);
            if ((cur & kAliveBit) == 0u || static_cast<uint32_t>(cur & kGenMask) != handle.generation || !slot.payload) {
                return {};
            }
            if (!predicate(*slot.payload)) {
                if (rejectedOut) {
                    *rejectedOut = true;
                }
                return {};
            }
            slot.control.fetch_and(~kAliveBit, std::memory_order_acq_rel);
            while ((slot.control.load(std::memory_order_acquire) & kReaderMask) != 0u) {
                std::this_thread::yield();
            }
            auto           removed = std::move(slot.payload);
            const uint32_t nextGen = (handle.generation == UINT32_MAX) ? 1u : (handle.generation + 1u);
            slot.control.store(static_cast<uint64_t>(nextGen), std::memory_order_release);
            freeList.push_back(handle.index);
            aliveCount.fetch_sub(1u, std::memory_order_relaxed);
            return removed;
        }

        std::vector<std::shared_ptr<Payload>> TakeAll() noexcept
        {
            std::vector<std::shared_ptr<Payload>> removed;
            std::lock_guard                       lock(allocMutex);
            removed.reserve(aliveCount.load(std::memory_order_relaxed));
            for (uint32_t i = 0; i < nextIndex; ++i) {
                Page *page = pages[i >> kPageShift].load(std::memory_order_acquire);
                if (!page) {
                    continue;
                }
                Slot          &slot = page->slots[i & kPageMask];
                const uint64_t cur  = slot.control.load(std::memory_order_acquire);
                if ((cur & kAliveBit) == 0u) {
                    continue;
                }
                slot.control.fetch_and(~kAliveBit, std::memory_order_acq_rel);
                while ((slot.control.load(std::memory_order_acquire) & kReaderMask) != 0u) {
                    std::this_thread::yield();
                }
                if (slot.payload) {
                    removed.push_back(std::move(slot.payload));
                }
                const uint32_t gen     = static_cast<uint32_t>(cur & kGenMask);
                const uint32_t nextGen = (gen == UINT32_MAX) ? 1u : (gen + 1u);
                slot.control.store(static_cast<uint64_t>(nextGen), std::memory_order_release);
                freeList.push_back(i);
            }
            aliveCount.store(0u, std::memory_order_release);
            return removed;
        }

        void Clear() noexcept
        {
            auto dropped = TakeAll();
            dropped.clear();
        }

        uint32_t AliveCount() const noexcept
        {
            return aliveCount.load(std::memory_order_acquire);
        }

        template <class Fn>
        void ForEachAlive(Fn &&fn) const
        {
            std::lock_guard lock(allocMutex);
            for (uint32_t i = 0; i < nextIndex; ++i) {
                Page *page = pages[i >> kPageShift].load(std::memory_order_acquire);
                if (!page) {
                    continue;
                }
                const Slot    &slot = page->slots[i & kPageMask];
                const uint64_t cur  = slot.control.load(std::memory_order_acquire);
                if ((cur & kAliveBit) != 0u && slot.payload) {
                    fn(BackendHandle<Tag>{i, static_cast<uint32_t>(cur & kGenMask)}, *slot.payload);
                }
            }
        }

    private:
        static constexpr uint64_t kGenMask    = 0xFFFFFFFFull;
        static constexpr uint64_t kReaderOne  = 1ull << 32u;
        static constexpr uint64_t kReaderMask = ((1ull << 31u) - 1ull) << 32u;
        static constexpr uint64_t kAliveBit   = 1ull << 63u;

        struct Slot {
            mutable std::atomic_uint64_t control{1ull};
            std::shared_ptr<Payload>     payload;
        };

        struct Page {
            std::array<Slot, kPageSize> slots{};
        };

        std::array<std::atomic<Page *>, kMaxPages> pages{};
        mutable std::mutex                         allocMutex;
        std::vector<uint32_t>                      freeList;
        uint32_t                                   nextIndex = 0u;
        std::atomic_uint32_t                       aliveCount{0u};
    };

} // namespace sky::aurora
