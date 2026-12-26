//
// Created on 2026/04/02.
//

#include <MetalSync.h>

#include "MetalSharedEvent.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <MetalDevice.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <core/logger/Logger.h>
#include <memory>

namespace sky::aurora {

    namespace {
        constexpr uint64_t kMaxBoundedWaitNs = 365ull * 24ull * 3600ull * 1'000'000'000ull;

        std::chrono::steady_clock::time_point ComputeWaitDeadline(uint64_t timeoutNs) noexcept
        {
            return std::chrono::steady_clock::now() + std::chrono::nanoseconds(std::min(timeoutNs, kMaxBoundedWaitNs));
        }
    } // namespace

    struct MetalFence::WaitCore {
        std::mutex              mutex;
        std::condition_variable cv;
        uint64_t                wakeEpoch = 0u;

        void Signal() noexcept
        {
            {
                std::lock_guard lock(mutex);
                ++wakeEpoch;
            }
            cv.notify_all();
        }
    };

    bool CreateMetalSharedEvent(MetalDevice &device, uint64_t initialValue, void *&outEvent)
    {
        if (@available(macOS 10.14, iOS 12.0, *)) {
            auto              *metalDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
            id<MTLSharedEvent> event       = [metalDevice newSharedEvent];
            if (event == nil) {
                return false;
            }
            if (initialValue > 0) {
                event.signaledValue = initialValue;
            }
            outEvent = (__bridge_retained void *)event;
            return true;
        }
        return false;
    }

    void ReleaseMetalSharedEvent(void *&event)
    {
        if (event != nullptr) {
            if (@available(macOS 10.14, iOS 12.0, *)) {
                (void)(__bridge_transfer id<MTLSharedEvent>)event;
            } else {
                (void)(__bridge_transfer id)event;
            }
            event = nullptr;
        }
    }

    // ---- MetalFence -------------------------------------------------------------

    MetalFence::MetalFence(MetalDevice &dev) : device(dev), waitCore(std::make_shared<WaitCore>())
    {
    }

    MetalFence::~MetalFence()
    {
        if (submittedCommand) {
            (void)(__bridge_transfer NSArray *)submittedCommand;
            submittedCommand = nullptr;
        }
        ReleaseMetalSharedEvent(sharedEvent);
        if (waitCore) {
            waitCore->Signal();
        }
    }

    const Device *MetalFence::GetDevice() const noexcept
    {
        return &device;
    }

    bool MetalFence::Init(const Descriptor &desc)
    {
        pendingValue = desc.createSignaled ? 0 : 1;
        return CreateMetalSharedEvent(device, 0, sharedEvent);
    }

    void MetalFence::Wait()
    {
        WaitFor(UINT64_MAX);
    }

    void MetalFence::Reset()
    {
        const auto result = TryReset();
        if (!result.Succeeded()) {
            LOG_E("AuroraMetal", "cannot reset a submitted fence");
        }
    }

    bool MetalFence::IsSignaled()
    {
        return Query().status == FenceStatus::SIGNALED;
    }

    bool MetalFence::WaitFor(uint64_t timeoutNs)
    {
        const auto initial = Query();
        if (initial.status != FenceStatus::PENDING) {
            return initial.status == FenceStatus::SIGNALED;
        }
        if (timeoutNs == 0u) {
            return false;
        }

        if (@available(macOS 10.14, iOS 12.0, *)) {
            @autoreleasepool {
                id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
                if (event == nil || !waitCore) {
                    return false;
                }
                MTLSharedEventListener *fallbackListener = nil;
                MTLSharedEventListener *listener         = nil;
                if (void *shared = device.GetSharedEventListener(); shared != nullptr) {
                    listener = (__bridge MTLSharedEventListener *)shared;
                } else {
                    fallbackListener = [[MTLSharedEventListener alloc] init];
                    listener         = fallbackListener;
                }
                if (listener == nil) {
                    return false;
                }

                const bool infinite         = (timeoutNs == UINT64_MAX);
                const auto deadline         = infinite ? std::chrono::steady_clock::time_point::max() : ComputeWaitDeadline(timeoutNs);
                uint64_t   registeredTarget = 0u;

                for (;;) {
                    uint64_t observedEpoch = 0u;
                    {
                        std::lock_guard wlock(waitCore->mutex);
                        observedEpoch = waitCore->wakeEpoch;
                    }

                    const uint64_t target = pendingValue.load(std::memory_order_acquire);
                    if (target > 0u && target != registeredTarget) {
                        registeredTarget                   = target;
                        std::shared_ptr<WaitCore> coreCopy = waitCore;
                        [event notifyListener:listener
                                      atValue:target
                                        block:^(id<MTLSharedEvent>, uint64_t) {
                                            if (coreCopy) {
                                                coreCopy->Signal();
                                            }
                                        }];
                    }

                    const auto state = Query();
                    if (state.status != FenceStatus::PENDING) {
                        return state.status == FenceStatus::SIGNALED;
                    }

                    std::unique_lock wlock(waitCore->mutex);
                    auto             pred = [&]() { return waitCore->wakeEpoch != observedEpoch; };
                    if (infinite) {
                        waitCore->cv.wait(wlock, pred);
                    } else if (!waitCore->cv.wait_until(wlock, deadline, pred)) {
                        wlock.unlock();
                        return Query().status == FenceStatus::SIGNALED;
                    }
                }
            }
        }
        return false;
    }

    GpuOperationResult MetalFence::TryReset() noexcept
    {
        const auto state = Query();
        if (state.status == FenceStatus::FAILED) {
            return {state.error};
        }
        return TakeNextValue() ? GpuOperationResult{} : GpuOperationResult{{GpuErrorCode::INVALID_ARGUMENT}};
    }

    FenceQueryResult MetalFence::QuerySubmitted() const
    {
        bool pending = false;
        if (submittedCommand) {
            for (id<MTLCommandBuffer> command in (__bridge NSArray *)submittedCommand) {
                if (command.status == MTLCommandBufferStatusError) {
                    return {FenceStatus::FAILED, {GpuErrorCode::NATIVE_ERROR, command.error ? command.error.code : 0}};
                }
                pending |= command.status != MTLCommandBufferStatusCompleted;
            }
        }
        return {pending ? FenceStatus::PENDING : FenceStatus::SIGNALED};
    }

    FenceQueryResult MetalFence::Query() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto                  submitted = QuerySubmitted();
        if (submitted.status != FenceStatus::SIGNALED) {
            return submitted;
        }
        if (@available(macOS 10.14, iOS 12.0, *)) {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
            if (event) {
                return {event.signaledValue >= pendingValue.load() ? FenceStatus::SIGNALED : FenceStatus::PENDING};
            }
            return {FenceStatus::FAILED, {GpuErrorCode::NATIVE_ERROR}};
        }
        return {FenceStatus::FAILED, {GpuErrorCode::UNSUPPORTED}};
    }

    GpuOperationResult MetalFence::ArmSubmission(void *commands, uint64_t &value)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto                  submitted = QuerySubmitted();
        if (submitted.status == FenceStatus::FAILED) {
            return {submitted.error};
        }
        if (!commands || submitted.status == FenceStatus::PENDING || nextValue == UINT64_MAX) {
            return {{GpuErrorCode::INVALID_ARGUMENT}};
        }
        if (submittedCommand) {
            (void)(__bridge_transfer NSArray *)submittedCommand;
        }
        NSArray *commandArray = (__bridge NSArray *)commands;
        submittedCommand      = (__bridge_retained void *)commandArray;
        value                 = ++nextValue;
        pendingValue          = value;

        // Wake waiters on command completion or GPU error even if an errored command skips encodeSignalEvent.
        std::shared_ptr<WaitCore> coreCopy = waitCore;
        for (id<MTLCommandBuffer> command in commandArray) {
            if (command.status == MTLCommandBufferStatusNotEnqueued) {
                [command addCompletedHandler:^(id<MTLCommandBuffer>) {
                    if (coreCopy) {
                        coreCopy->Signal();
                    }
                }];
            }
        }
        return {};
    }

    uint64_t MetalFence::TakeNextValue()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (QuerySubmitted().status != FenceStatus::SIGNALED || nextValue == UINT64_MAX) {
            return 0;
        }
        if (submittedCommand) {
            (void)(__bridge_transfer NSArray *)submittedCommand;
            submittedCommand = nullptr;
        }
        pendingValue = ++nextValue;
        return pendingValue;
    }

    // ---- MetalSemaphore ---------------------------------------------------------

    MetalSemaphore::MetalSemaphore(MetalDevice &dev) : device(dev)
    {
    }

    MetalSemaphore::~MetalSemaphore()
    {
        ReleaseMetalSharedEvent(sharedEvent);
    }

    const Device *MetalSemaphore::GetDevice() const noexcept
    {
        return &device;
    }

    bool MetalSemaphore::Init(const Descriptor &desc)
    {
        type                = desc.type;
        const uint64_t init = (type == SemaphoreType::TIMELINE) ? desc.initialValue : 0;
        return CreateMetalSharedEvent(device, init, sharedEvent);
    }

    void MetalSemaphore::Signal(uint64_t value)
    {
        // Timeline-only host signal; binary semaphores ignore.
        if (type != SemaphoreType::TIMELINE) {
            return;
        }
        if (@available(macOS 10.14, iOS 12.0, *)) {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
            if (event != nil && value > event.signaledValue) {
                event.signaledValue = value;
            }
        }
    }

    bool MetalSemaphore::Wait(uint64_t value, uint64_t timeoutNs)
    {
        if (type != SemaphoreType::TIMELINE) {
            return false;
        }
        if (@available(macOS 10.14, iOS 12.0, *)) {
            @autoreleasepool {
                id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
                if (event == nil) {
                    return false;
                }
                if (event.signaledValue >= value) {
                    return true;
                }
                if (timeoutNs == 0u) {
                    return false;
                }
                MTLSharedEventListener *fallbackListener = nil;
                MTLSharedEventListener *listener         = nil;
                if (void *shared = device.GetSharedEventListener(); shared != nullptr) {
                    listener = (__bridge MTLSharedEventListener *)shared;
                } else {
                    fallbackListener = [[MTLSharedEventListener alloc] init];
                    listener         = fallbackListener;
                }
                if (listener == nil) {
                    return false;
                }

                struct SemWaitState {
                    std::mutex              mutex;
                    std::condition_variable cv;
                    bool                    signaled = false;
                };
                auto waitState = std::make_shared<SemWaitState>();
                [event notifyListener:listener
                              atValue:value
                                block:^(id<MTLSharedEvent>, uint64_t) {
                                    {
                                        std::lock_guard lock(waitState->mutex);
                                        waitState->signaled = true;
                                    }
                                    waitState->cv.notify_all();
                                }];

                const bool       infinite = (timeoutNs == UINT64_MAX);
                std::unique_lock lock(waitState->mutex);
                auto             pred = [&]() { return waitState->signaled || event.signaledValue >= value; };
                if (infinite) {
                    waitState->cv.wait(lock, pred);
                    return true;
                }
                return waitState->cv.wait_until(lock, ComputeWaitDeadline(timeoutNs), pred);
            }
        }
        return false;
    }

    uint64_t MetalSemaphore::GetCurrentValue() const
    {
        if (@available(macOS 10.14, iOS 12.0, *)) {
            id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
            return event != nil ? event.signaledValue : 0u;
        }
        return 0u;
    }

    uint64_t MetalSemaphore::AdvanceBinarySignalValue()
    {
        return ++binaryValue;
    }

    uint64_t MetalSemaphore::GetBinaryWaitValue() const
    {
        return binaryValue.load();
    }

} // namespace sky::aurora
