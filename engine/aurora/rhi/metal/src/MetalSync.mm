//
// Created on 2026/04/02.
//

#include <MetalSync.h>

#include "MetalSharedEvent.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <MetalDevice.h>
#include <condition_variable>
#include <memory>

namespace sky::aurora {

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
        const auto initial = Query();
        if (initial.status != FenceStatus::PENDING) {
            return;
        }

        if (@available(macOS 10.14, iOS 12.0, *)) {
            @autoreleasepool {
                id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)sharedEvent;
                if (event == nil || !waitCore) {
                    return;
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
                    return;
                }

                uint64_t registeredTarget = 0u;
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
                        return;
                    }

                    std::unique_lock wlock(waitCore->mutex);
                    waitCore->cv.wait(wlock, [&]() { return waitCore->wakeEpoch != observedEpoch; });
                }
            }
        }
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

} // namespace sky::aurora
