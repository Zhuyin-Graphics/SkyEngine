//
// Aurora Metal Queue.
//

#include <MetalQueue.h>

#include <MetalCommandPool.h>
#include <MetalDevice.h>
#include <MetalSync.h>
#include <aurora/rhi/SubmitInfo.h>
#include <core/logger/Logger.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>

namespace sky::aurora {

    MetalQueue::MetalQueue(MetalDevice &dev, QueueType t, void *nativeQueue) : Queue(dev), device(dev), type(t), queue(nativeQueue)
    {
    }

    MetalQueue::~MetalQueue()
    {
        if (queue != nullptr) {
            id<MTLCommandQueue> q = (__bridge_transfer id<MTLCommandQueue>)queue;
            q                     = nil;
            queue                 = nullptr;
        }
    }

    void MetalQueue::Submit(const SubmitInfo &info)
    {
        const auto result = TrySubmit(info);
        if (result.status != QueueSubmitStatus::ACCEPTED)
            LOG_E("AuroraMetal", "queue submission failed: %u (%lld)", static_cast<unsigned>(result.error.code), result.error.nativeCode);
    }

    QueueSubmitResult MetalQueue::TrySubmit(const SubmitInfo &info) noexcept
    {
        @autoreleasepool {
            auto nativeQueue = (__bridge id<MTLCommandQueue>)queue;
            if (!nativeQueue || (info.fence && info.fence->GetDevice() != &device))
                return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            for (const auto &wait : info.waitSemaphores)
                if (!wait.semaphore || wait.semaphore->GetDevice() != &device)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            for (const auto &signal : info.signalSemaphores)
                if (!signal.semaphore || signal.semaphore->GetDevice() != &device)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
            std::vector<id<MTLCommandBuffer>> commands;
            for (auto *command : info.commandBuffers) {
                if (!command || command->GetDevice() != &device)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
                const auto *metalCommand   = static_cast<MetalCommandBuffer *>(command);
                const auto  recordingError = metalCommand->GetRecordingError();
                if (recordingError.code != GpuErrorCode::NONE)
                    return {QueueSubmitStatus::REJECTED, recordingError};
                auto native = (__bridge id<MTLCommandBuffer>)metalCommand->GetNativeHandle();
                if (!native || native.commandQueue != nativeQueue || native.status != MTLCommandBufferStatusNotEnqueued)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
                if (std::find(commands.begin(), commands.end(), native) != commands.end())
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::INVALID_ARGUMENT}};
                commands.push_back(native);
            }
            id<MTLCommandBuffer> waits = nil;
            if (!info.waitSemaphores.empty()) {
                // Waits precede recorded work; appending them to an already encoded buffer would wait too late.
                waits = [nativeQueue commandBuffer];
                if (!waits)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::OUT_OF_MEMORY}};
            }
            if (commands.empty()) {
                auto empty = [nativeQueue commandBuffer];
                if (!empty)
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::OUT_OF_MEMORY}};
                commands.push_back(empty);
            }
            auto last = commands.back();
            if (info.fence) {
                auto           *fence    = static_cast<MetalFence *>(info.fence);
                NSMutableArray *retained = [NSMutableArray arrayWithCapacity:commands.size() + (waits ? 1 : 0)];
                if (waits)
                    [retained addObject:waits];
                for (auto command : commands)
                    [retained addObject:command];
                uint64_t   value = 0;
                const auto armed = fence->ArmSubmission((__bridge void *)retained, value);
                if (!armed.Succeeded())
                    return {QueueSubmitStatus::REJECTED, armed.error};
                [last encodeSignalEvent:(__bridge id<MTLSharedEvent>)fence->GetSharedEvent() value:value];
            }
            for (const auto &wait : info.waitSemaphores) {
                auto *semaphore = static_cast<MetalSemaphore *>(wait.semaphore);
                auto  event     = (__bridge id<MTLSharedEvent>)semaphore->GetSharedEvent();
                [waits encodeWaitForEvent:event value:semaphore->GetType() == SemaphoreType::TIMELINE ? wait.value : semaphore->GetBinaryWaitValue()];
            }
            for (const auto &signal : info.signalSemaphores) {
                auto *semaphore = static_cast<MetalSemaphore *>(signal.semaphore);
                auto  event     = (__bridge id<MTLSharedEvent>)semaphore->GetSharedEvent();
                [last encodeSignalEvent:event
                                  value:semaphore->GetType() == SemaphoreType::TIMELINE ? signal.value : semaphore->AdvanceBinarySignalValue()];
            }
            auto drainCommitted = [&]() {
                if (waits) {
                    [waits waitUntilCompleted];
                }
                for (auto command : commands) {
                    [command waitUntilCompleted];
                }
            };
            if (waits) {
                [waits commit];
                if (waits.status == MTLCommandBufferStatusError) {
                    const int64_t nativeErr = waits.error ? waits.error.code : 0;
                    // Drain committed work before returning REJECTED so callers can safely reuse slot resources.
                    for (auto command : commands) {
                        [command commit];
                    }
                    drainCommitted();
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::NATIVE_ERROR, nativeErr}};
                }
            }
            for (auto command : commands) {
                [command commit];
            }
            for (auto command : commands) {
                if (command.status == MTLCommandBufferStatusError) {
                    const int64_t nativeErr = command.error ? command.error.code : 0;
                    drainCommitted();
                    return {QueueSubmitStatus::REJECTED, {GpuErrorCode::NATIVE_ERROR, nativeErr}};
                }
            }
            return {QueueSubmitStatus::ACCEPTED, {}};
        }
    }

    void MetalQueue::WaitIdle()
    {
        id<MTLCommandQueue>  mtlQueue = (__bridge id<MTLCommandQueue>)queue;
        id<MTLCommandBuffer> cb       = [mtlQueue commandBuffer];
        if (cb == nil) {
            return;
        }
        [cb commit];
        [cb waitUntilCompleted];
    }

} // namespace sky::aurora
