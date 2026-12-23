#include "MetalBindlessTable.h"

#include <MetalBuffer.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <MetalSampler.h>
#include <core/logger/Logger.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <unordered_set>

static const char *TAG = "AuroraMetalBindless";

namespace sky::aurora {

    MetalBindlessTable::MetalBindlessTable(MetalDevice &device) : device(device)
    {
    }

    MetalBindlessTable::~MetalBindlessTable()
    {
        Shutdown();
    }

    void MetalBindlessTable::Shutdown() noexcept
    {
        std::lock_guard lock(writeMutex);
        @autoreleasepool {
            for (auto &entry : residentSlots) {
                if (entry.resource != nullptr) {
                    (void)(__bridge_transfer id<MTLResource>)entry.resource;
                    entry.resource = nullptr;
                }
                entry.heap  = nullptr;
                entry.alive = false;
            }
            residentSlots.clear();
            if (resourceTableBuffer != nullptr) {
                (void)(__bridge_transfer id<MTLBuffer>)resourceTableBuffer;
                resourceTableBuffer = nullptr;
            }
            if (samplerTableBuffer != nullptr) {
                (void)(__bridge_transfer id<MTLBuffer>)samplerTableBuffer;
                samplerTableBuffer = nullptr;
            }
        }
        slots.Clear();
        initialized = false;
    }

    bool MetalBindlessTable::Init(uint32_t maxResources, uint32_t maxSamplers)
    {
        Shutdown();
        if (maxResources == 0u || maxSamplers == 0u) {
            return false;
        }
        if (@available(macOS 13.0, iOS 16.0, *)) {
            @autoreleasepool {
                id<MTLDevice> mtlDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
                if (mtlDevice == nil) {
                    return false;
                }
                const NSUInteger resBytes = static_cast<NSUInteger>(maxResources) * sizeof(uint64_t);
                const NSUInteger smpBytes = static_cast<NSUInteger>(maxSamplers) * sizeof(uint64_t);
                id<MTLBuffer>    resBuf   = [mtlDevice newBufferWithLength:resBytes options:MTLResourceStorageModeShared];
                id<MTLBuffer>    smpBuf   = [mtlDevice newBufferWithLength:smpBytes options:MTLResourceStorageModeShared];
                if (resBuf == nil || smpBuf == nil) {
                    LOG_E(TAG, "Failed to allocate Metal bindless handle table buffers");
                    return false;
                }
                std::memset([resBuf contents], 0, resBytes);
                std::memset([smpBuf contents], 0, smpBytes);
                resourceTableBuffer = (__bridge_retained void *)resBuf;
                samplerTableBuffer  = (__bridge_retained void *)smpBuf;
                residentSlots.assign(maxResources, ResidentSlot{});
                slots.Reset(maxResources, maxSamplers);
                initialized = true;
                return true;
            }
        }
        return false;
    }

    std::variant<FrameError, BindlessHandle> MetalBindlessTable::RegisterImage(Image *image, BindlessResourceKind kind)
    {
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires macOS 13+ / iOS 16+"};
        }
        if (kind != BindlessResourceKind::SAMPLED_IMAGE && kind != BindlessResourceKind::STORAGE_IMAGE) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image requires SAMPLED_IMAGE or STORAGE_IMAGE kind"};
        }
        if (!image || image->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless image belongs to another device or is null"};
        }
        auto      *mtlImg  = static_cast<MetalImage *>(image);
        const bool storage = kind == BindlessResourceKind::STORAGE_IMAGE;
        if (!mtlImg->GetDescriptor().usage.TestBit(storage ? ImageUsageFlagBit::STORAGE : ImageUsageFlagBit::SAMPLED)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless image lacks required SAMPLED or STORAGE usage"};
        }

        if (@available(macOS 13.0, iOS 16.0, *)) {
            id<MTLTexture> tex = (__bridge id<MTLTexture>)mtlImg->GetNativeHandle();
            if (tex == nil) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless image has no native MTLTexture"};
            }
            auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(mtlImg->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            std::lock_guard lock(writeMutex);
            auto           *table  = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
            table[handle.index]    = tex.gpuResourceID._impl;
            auto &resSlot          = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
            }
            id<MTLResource> res = tex;
            resSlot.resource    = (__bridge_retained void *)res;
            resSlot.heap        = (__bridge void *)[res heap];
            resSlot.writable    = storage;
            resSlot.alive       = true;
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    std::variant<FrameError, BindlessHandle>
    MetalBindlessTable::RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range)
    {
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires macOS 13+ / iOS 16+"};
        }
        if (kind != BindlessResourceKind::STORAGE_BUFFER && kind != BindlessResourceKind::UNIFORM_BUFFER) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer requires STORAGE_BUFFER or UNIFORM_BUFFER kind"};
        }
        if (!buffer || buffer->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless buffer belongs to another device or is null"};
        }
        auto      *mtlBuf  = static_cast<MetalBuffer *>(buffer);
        const bool uniform = kind == BindlessResourceKind::UNIFORM_BUFFER;
        if (!mtlBuf->GetDescriptor().usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless buffer lacks required UNIFORM or STORAGE usage"};
        }
        if (offset >= mtlBuf->GetSize()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless buffer offset exceeds buffer size"};
        }
        const uint64_t resolvedRange = range == 0u ? (mtlBuf->GetSize() - offset) : range;
        if (resolvedRange == 0u || resolvedRange > mtlBuf->GetSize() - offset) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless buffer range exceeds buffer size"};
        }

        if (@available(macOS 13.0, iOS 16.0, *)) {
            id<MTLBuffer> buf = (__bridge id<MTLBuffer>)mtlBuf->GetNativeHandle();
            if (buf == nil) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless buffer has no native MTLBuffer"};
            }
            auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(mtlBuf->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            std::lock_guard lock(writeMutex);
            auto           *table = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
            table[handle.index]   = buf.gpuAddress + offset;
            auto &resSlot         = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
            }
            id<MTLResource> res = buf;
            resSlot.resource    = (__bridge_retained void *)res;
            resSlot.heap        = (__bridge void *)[res heap];
            resSlot.writable    = !uniform;
            resSlot.alive       = true;
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    std::variant<FrameError, BindlessHandle> MetalBindlessTable::RegisterSampler(Sampler *sampler)
    {
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires macOS 13+ / iOS 16+"};
        }
        if (!sampler || sampler->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler belongs to another device or is null"};
        }
        auto *mtlSmp = static_cast<MetalSampler *>(sampler);
        if (@available(macOS 13.0, iOS 16.0, *)) {
            id<MTLSamplerState> smp = (__bridge id<MTLSamplerState>)mtlSmp->GetNativeHandle();
            if (smp == nil) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless sampler has no native MTLSamplerState"};
            }
            auto allocated = slots.Allocate(BindlessResourceKind::SAMPLER, reinterpret_cast<uint64_t>(mtlSmp->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            std::lock_guard lock(writeMutex);
            auto           *table = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)samplerTableBuffer contents]);
            table[handle.index]   = smp.gpuResourceID._impl;
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    FrameOperationResult MetalBindlessTable::Unregister(BindlessHandle handle) noexcept
    {
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table is not initialized"};
        }
        const auto freed = slots.Free(handle);
        if (std::holds_alternative<FrameError>(freed)) {
            return freed;
        }
        std::lock_guard lock(writeMutex);
        if (handle.kind == BindlessResourceKind::SAMPLER) {
            auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)samplerTableBuffer contents]);
            table[handle.index] = 0ull;
        } else if (handle.index < residentSlots.size()) {
            auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
            table[handle.index] = 0ull;
            auto &resSlot       = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
                resSlot.resource = nullptr;
            }
            resSlot.heap  = nullptr;
            resSlot.alive = false;
        }
        return FrameOperationComplete{};
    }

    void MetalBindlessTable::EncodeResidency(void *nativeEncoder, bool isRenderEncoder) const noexcept
    {
        if (!initialized || nativeEncoder == nullptr || slots.LiveResourceCount() == 0u) {
            return;
        }
        std::lock_guard lock(writeMutex);
        std::unordered_set<void *> seenHeaps;
        if (isRenderEncoder) {
            id<MTLRenderCommandEncoder> enc    = (__bridge id<MTLRenderCommandEncoder>)nativeEncoder;
            const MTLRenderStages       stages = MTLRenderStageVertex | MTLRenderStageFragment;
            for (const auto &entry : residentSlots) {
                if (!entry.alive || entry.resource == nullptr) {
                    continue;
                }
                if (entry.heap != nullptr) {
                    if (seenHeaps.insert(entry.heap).second) {
                        [enc useHeap:(__bridge id<MTLHeap>)entry.heap stages:stages];
                    }
                    continue;
                }
                const MTLResourceUsage usage = entry.writable ? (MTLResourceUsageRead | MTLResourceUsageWrite) : MTLResourceUsageRead;
                [enc useResource:(__bridge id<MTLResource>)entry.resource usage:usage stages:stages];
            }
        } else {
            id<MTLComputeCommandEncoder> enc = (__bridge id<MTLComputeCommandEncoder>)nativeEncoder;
            for (const auto &entry : residentSlots) {
                if (!entry.alive || entry.resource == nullptr) {
                    continue;
                }
                if (entry.heap != nullptr) {
                    if (seenHeaps.insert(entry.heap).second) {
                        [enc useHeap:(__bridge id<MTLHeap>)entry.heap];
                    }
                    continue;
                }
                const MTLResourceUsage usage = entry.writable ? (MTLResourceUsageRead | MTLResourceUsageWrite) : MTLResourceUsageRead;
                [enc useResource:(__bridge id<MTLResource>)entry.resource usage:usage];
            }
        }
    }

} // namespace sky::aurora
