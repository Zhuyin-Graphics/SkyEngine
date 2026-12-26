#pragma once

#include <aurora/backend/RenderWorkerContext.h>
#include <aurora/renderer/RendererTypes.h>
#include <common/FrameGraphArena.h>
#include <core/async/ThreadPool.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>

namespace sky::aurora {

    enum class CoordinatorWakeBit : uint32_t {
        NONE            = 0u,
        PACKET_ARRIVED  = 1u << 0,
        PREPARE_DONE    = 1u << 1,
        ENCODE_DONE     = 1u << 2,
        GPU_COMPLETED   = 1u << 3,
        CONTROL_CHANGED = 1u << 4,
        SHUTDOWN        = 1u << 5,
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
    struct FrameWorkerContext final : RenderWorkerContext {
        explicit FrameWorkerContext(size_t arenaInitialBytes)
            : prepareArenas{FrameGraphArena(arenaInitialBytes), FrameGraphArena(arenaInitialBytes)}
        {
        }

        void OnAttach(uint32_t threadIndex) override
        {
            RenderWorkerContext::OnAttach(threadIndex);
        }

        FrameGraphArena &PrepareArena(uint32_t parity) noexcept
        {
            return prepareArenas[parity & 1u];
        }

        std::array<FrameGraphArena, 2> prepareArenas;
    };

    struct RenderThreadSystemInit {
        uint32_t frameWorkers             = 0; // 0 selects clamp(cores - 2, 1, 6)
        size_t   prepareArenaInitialBytes = 64u * 1024u;
    };

    // Owns CoordinatorWakeup and RenderFramePool for short-latency Prepare/Encode overlap.
    class RenderThreadSystem final {
    public:
        static std::variant<RendererError, std::unique_ptr<RenderThreadSystem>> Create(const RenderThreadSystemInit &init = {});
        ~RenderThreadSystem();

        RenderThreadSystem(const RenderThreadSystem &)            = delete;
        RenderThreadSystem &operator=(const RenderThreadSystem &) = delete;

        ThreadPool             &FramePool() noexcept;
        const RenderWorkerPool *FrameWorkerPool() const noexcept;
        uint64_t                PoolGeneration() const noexcept;
        CoordinatorWakeup      &Wakeup() noexcept;

        uint32_t            FrameWorkerCount() const noexcept;
        FrameWorkerContext *GetFrameWorkerContext(uint32_t index) const noexcept;

        // Reset one PrepareArena parity across all frame workers at a frame boundary when unused.
        void ResetPrepareArena(uint32_t parity) noexcept;
        void Shutdown() noexcept;

    private:
        RenderThreadSystem(uint32_t frameWorkers, size_t arenaInitialBytes);

        CoordinatorWakeup               wakeup;
        uint64_t                        poolGeneration = 0;
        std::unique_ptr<ThreadPool>     framePool;
        std::optional<RenderWorkerPool> frameWorkerPool;
        std::atomic<bool>               shuttingDown{false};
    };

} // namespace sky::aurora
