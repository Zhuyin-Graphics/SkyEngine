//
// Created on 2026/04/02.
//

#include <MetalBuffer.h>

#include "MetalUtils.h"
#include <MetalDevice.h>
#include <core/logger/Logger.h>

#include <cstdint>

static const char *TAG = "AuroraMetal";

namespace sky::aurora {

    MetalBuffer::MetalBuffer(MetalDevice &dev) : device(dev)
    {
    }

    MetalBuffer::~MetalBuffer()
    {
        if (buffer != nullptr) {
            (void)(__bridge_transfer id<MTLBuffer>)buffer;
            buffer = nullptr;
        }
        owningHeap = {};
    }

    bool MetalBuffer::Init(const Descriptor &desc)
    {
        if (desc.size == 0) {
            LOG_E(TAG, "buffer size must be greater than zero");
            return false;
        }

        auto *metalDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
        if (metalDevice == nil) {
            LOG_E(TAG, "invalid Metal device for buffer creation");
            return false;
        }

        auto options = ToMetalBufferOptions(desc.usage, desc.memory);
        if (@available(macOS 10.15, iOS 13.0, *)) {
            options |= MTLResourceHazardTrackingModeTracked;
        }
        if (desc.size > UINT64_MAX - 3u) {
            LOG_E(TAG, "buffer size overflow on 4-byte Metal alignment, size = %llu", desc.size);
            return false;
        }
        // Pad native MTLBuffer allocation to 4 bytes so macOS blit copies with 4-byte alignment never exceed backing length.
        const uint64_t allocSize = (desc.size + 3u) & ~uint64_t(3u);
        auto *nativeBuffer       = [metalDevice newBufferWithLength:static_cast<NSUInteger>(allocSize) options:options];
        if (nativeBuffer == nil) {
            LOG_E(TAG, "newBufferWithLength failed, size = %llu", desc.size);
            return false;
        }

        buffer               = (__bridge_retained void *)nativeBuffer;
        descriptor           = desc;
        descriptor.debugName = nullptr;

#if SKY_ENABLE_RESOURCE_NAME
        if (desc.debugName != nullptr) {
            [nativeBuffer setLabel:[NSString stringWithUTF8String:desc.debugName]];
        }
#endif

        return true;
    }

    bool MetalBuffer::InitAliased(TransientMemoryHeap &heap, void *mtlHeapPtr, uint64_t offset, const Descriptor &desc)
    {
        if (desc.size == 0 || mtlHeapPtr == nullptr) {
            LOG_E(TAG, "invalid aliased Metal buffer size or heap");
            return false;
        }
        if (@available(macOS 10.15, iOS 13.0, *)) {
            auto *mtlHeap      = (__bridge id<MTLHeap>)mtlHeapPtr;
            auto  options      = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeTracked;
            auto *nativeBuffer = [mtlHeap newBufferWithLength:desc.size options:options offset:offset];
            if (nativeBuffer == nil) {
                LOG_E(TAG, "MTLHeap newBufferWithLength failed, size=%llu offset=%llu", desc.size, offset);
                return false;
            }
            buffer               = (__bridge_retained void *)nativeBuffer;
            owningHeap           = &heap;
            descriptor           = desc;
            descriptor.debugName = nullptr;
            return true;
        }
        return false;
    }

    const Device *MetalBuffer::GetDevice() const noexcept
    {
        return &device;
    }

    uint8_t *MetalBuffer::Map()
    {
        if (buffer == nullptr) {
            return nullptr;
        }
        return static_cast<uint8_t *>([(__bridge id<MTLBuffer>)buffer contents]);
    }

} // namespace sky::aurora
