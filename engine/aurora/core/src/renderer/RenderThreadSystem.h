#pragma once

#include <aurora/renderer/RendererTypes.h>
#include <common/FrameGraphArena.h>
#include <core/async/ThreadPool.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

namespace sky::aurora {

    enum class CoordinatorWakeBit : uint32_t {
        NONE            = 0u,
        PACKET_ARRIVED  = 1u << 0,
        PREPARE_DONE    = 1u << 1,
        ENCODE_DONE     = 1u << 2,
        GPU_COMPLETED   = 1u << 3,
        ASYNC_JOB_DONE  = 1u << 4,
        CONTROL_CHANGED = 1u << 5,
        SHUTDOWN        = 1u << 6,
    };

    constexpr uint32_t WakeBitValue(CoordinatorWakeBit bit) noexcept
    {
        return static_cast<uint32_t>(bit);
    }

    constexpr uint32_t operator|(CoordinatorWakeBit a, CoordinatorWakeBit b) noexcept
    {
        return WakeBitValue(a) | WakeBitValue(b);
    }

    constexpr bool HasWakeBit(uint32_t mask, CoordinatorWakeBit bit) noexcept
    {
        return (mask & WakeBitValue(bit)) != 0u;
    }

    // Event-driven wakeup primitive for the Coordinator thread; zero periodic wakeups when idle.
    class CoordinatorWakeup final {
    public:
        void     Wake(CoordinatorWakeBit bit) noexcept;
        void     WakeMask(uint32_t bits) noexcept;
        uint32_t ConsumePending() noexcept;
        uint32_t Wait() noexcept;
        uint32_t WaitFor(std::chrono::milliseconds timeout) noexcept;
        uint64_t WakeCount() const noexcept;

    private:
        mutable std::mutex      mutex;
        std::condition_variable cv;
        uint32_t                pendingBits = 0;
        std::atomic<uint64_t>   wakeCount{0};
    };

    // Per-worker context for RenderFramePool with double-buffered Prepare arenas decoupled from FrameSlot.
    struct FrameWorkerContext final : ThreadContext {
        explicit FrameWorkerContext(size_t arenaInitialBytes)
            : prepareArenas{FrameGraphArena(arenaInitialBytes), FrameGraphArena(arenaInitialBytes)}
        {
        }

        void OnAttach(uint32_t threadIndex) override
        {
            workerIndex = threadIndex;
        }

        FrameGraphArena &PrepareArena(uint32_t parity) noexcept
        {
            return prepareArenas[parity & 1u];
        }

        uint32_t                        workerIndex = 0;
        std::array<FrameGraphArena, 2>  prepareArenas;
    };

    // Per-worker context for RenderBackgroundPool (decode, material packing, shader compile, readback).
    struct BackgroundWorkerContext final : ThreadContext {
        void OnAttach(uint32_t threadIndex) override
        {
            workerIndex = threadIndex;
        }

        uint32_t             workerIndex = 0;
        std::vector<uint8_t> scratchBuffer;
    };

    // Bounded MPSC queue delivering background completions to Coordinator and auto-waking it.
    class AsyncCompletionQueue final {
    public:
        AsyncCompletionQueue(CoordinatorWakeup &wakeup, size_t maxEntries = 4096);

        bool   Push(std::function<void()> callback, bool allowOverflow = false);
        size_t Drain(size_t maxItems = SIZE_MAX);
        size_t PendingCount() const noexcept;
        void   Close() noexcept;
        bool   IsClosed() const noexcept;

    private:
        CoordinatorWakeup                &wakeup;
        size_t                            maxEntries = 4096;
        mutable std::mutex                mutex;
        std::deque<std::function<void()>> queue;
        bool                              closed = false;
    };

    struct RenderThreadSystemInit {
        uint32_t frameWorkers             = 0; // 0 selects clamp(cores - 2, 1, 6)
        uint32_t backgroundWorkers        = 0; // 0 selects clamp(cores / 2, 1, 4)
        size_t   prepareArenaInitialBytes = 64u * 1024u;
        size_t   maxAsyncCompletions      = 4096;
    };

    // Owns RenderFramePool (short-latency Prepare/Encode) and RenderBackgroundPool (long-latency async work).
    class RenderThreadSystem final {
    public:
        static std::variant<RendererError, std::unique_ptr<RenderThreadSystem>> Create(const RenderThreadSystemInit &init = {});
        ~RenderThreadSystem();

        RenderThreadSystem(const RenderThreadSystem &)            = delete;
        RenderThreadSystem &operator=(const RenderThreadSystem &) = delete;

        ThreadPool           &FramePool() noexcept;
        ThreadPool           &BackgroundPool() noexcept;
        CoordinatorWakeup    &Wakeup() noexcept;
        AsyncCompletionQueue &AsyncCompletions() noexcept;

        uint32_t FrameWorkerCount() const noexcept;
        uint32_t BackgroundWorkerCount() const noexcept;
        uint32_t InFlightBackgroundJobs() const noexcept;

        FrameWorkerContext      *GetFrameWorkerContext(uint32_t index) const noexcept;
        BackgroundWorkerContext *GetBackgroundWorkerContext(uint32_t index) const noexcept;

        // Reset one PrepareArena parity across all frame workers at a frame boundary when unused.
        void ResetPrepareArena(uint32_t parity) noexcept;

        // Run work on RenderBackgroundPool and deliver optional completion callback to Coordinator.
        bool SubmitBackgroundJob(std::function<void(BackgroundWorkerContext &)> work,
                                 std::function<void()>                          onCoordinatorComplete = {});

        // Stop accepting new background work, wait for in-flight jobs to finish, and close completions.
        void Shutdown() noexcept;

    private:
        RenderThreadSystem(uint32_t frameWorkers, uint32_t backgroundWorkers, size_t arenaInitialBytes, size_t maxCompletions);

        CoordinatorWakeup           wakeup;
        AsyncCompletionQueue        asyncCompletions;
        std::unique_ptr<ThreadPool> framePool;
        std::unique_ptr<ThreadPool> backgroundPool;
        std::mutex                  submitMutex;
        std::atomic<uint32_t>       inFlightBackgroundJobs{0};
        std::atomic<bool>           shuttingDown{false};
    };

} // namespace sky::aurora
