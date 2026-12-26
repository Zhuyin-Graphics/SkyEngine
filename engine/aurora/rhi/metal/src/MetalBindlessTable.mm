#include "MetalBindlessTable.h"

#include <MetalBuffer.h>
#include <MetalDevice.h>
#include <MetalImage.h>
#include <MetalQueue.h>
#include <MetalSampler.h>
#include <core/logger/Logger.h>

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <cstring>
#include <vector>

static const char *TAG = "AuroraMetalBindless";

namespace sky::aurora {

    struct MetalBindlessTable::ResidencySnapshot {
        std::vector<id<MTLHeap>>                         ownedHeaps;
        std::vector<id<MTLResource>>                     ownedResources;
        std::vector<__unsafe_unretained id<MTLHeap>>     heaps;
        std::vector<__unsafe_unretained id<MTLResource>> readResources;
        std::vector<__unsafe_unretained id<MTLResource>> readWriteResources;
    };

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
        ShutdownLocked();
    }

    void MetalBindlessTable::ShutdownLocked() noexcept
    {
        std::shared_ptr<const ResidencySnapshot> droppedSnapshot;
        {
            std::unique_lock snapLock(snapshotMutex);
            droppedSnapshot = std::move(residencySnapshot);
        }
        droppedSnapshot.reset();

        @autoreleasepool {
#if defined(__MAC_15_0) || defined(__IPHONE_18_0)
            if (residencySet != nullptr) {
                if (@available(macOS 15.0, iOS 18.0, *)) {
                    id<MTLResidencySet> set = (__bridge_transfer id<MTLResidencySet>)residencySet;
                    const QueueType     targetQueues[] = {QueueType::GRAPHICS, QueueType::COMPUTE};
                    for (const QueueType qType : targetQueues) {
                        if (Queue *q = device.GetQueue(qType)) {
                            id<MTLCommandQueue> mtlQueue = (__bridge id<MTLCommandQueue>)static_cast<MetalQueue *>(q)->GetNativeHandle();
                            if (mtlQueue != nil) {
                                [mtlQueue removeResidencySet:set];
                            }
                        }
                    }
                    [set removeAllAllocations];
                    [set commit];
                }
                residencySet = nullptr;
            }
#endif
            residencySetActive.store(false, std::memory_order_release);
            residencyAllocRefs.clear();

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

    void MetalBindlessTable::AddResidencyAllocationLocked(void *nativeResource) noexcept
    {
#if defined(__MAC_15_0) || defined(__IPHONE_18_0)
        if (nativeResource == nullptr || residencySet == nullptr) {
            return;
        }
        if (@available(macOS 15.0, iOS 18.0, *)) {
            id<MTLResource>   res   = (__bridge id<MTLResource>)nativeResource;
            id<MTLAllocation> alloc = res;
            if (id<MTLHeap> heap = [res heap]; heap != nil) {
                alloc = heap;
            }
            void *allocKey = (__bridge void *)alloc;
            auto &refCount = residencyAllocRefs[allocKey];
            if (++refCount == 1u) {
                id<MTLResidencySet> set = (__bridge id<MTLResidencySet>)residencySet;
                [set addAllocation:alloc];
                [set commit];
            }
        }
#else
        (void)nativeResource;
#endif
    }

    void MetalBindlessTable::RemoveResidencyAllocationLocked(void *nativeResource) noexcept
    {
#if defined(__MAC_15_0) || defined(__IPHONE_18_0)
        if (nativeResource == nullptr || residencySet == nullptr) {
            return;
        }
        if (@available(macOS 15.0, iOS 18.0, *)) {
            id<MTLResource>   res   = (__bridge id<MTLResource>)nativeResource;
            id<MTLAllocation> alloc = res;
            if (id<MTLHeap> heap = [res heap]; heap != nil) {
                alloc = heap;
            }
            void      *allocKey = (__bridge void *)alloc;
            const auto it       = residencyAllocRefs.find(allocKey);
            if (it == residencyAllocRefs.end()) {
                return;
            }
            if (--it->second == 0u) {
                residencyAllocRefs.erase(it);
                id<MTLResidencySet> set = (__bridge id<MTLResidencySet>)residencySet;
                [set removeAllocation:alloc];
                [set commit];
            }
        }
#else
        (void)nativeResource;
#endif
    }

    void MetalBindlessTable::RebuildResidencySnapshotLocked() noexcept
    {
        auto next = std::make_shared<ResidencySnapshot>();
        for (const auto &entry : residentSlots) {
            if (!entry.alive || entry.resource == nullptr) {
                continue;
            }
            id<MTLResource> mtlRes = (__bridge id<MTLResource>)entry.resource;
            if (entry.heap != nullptr) {
                id<MTLHeap> mtlHeap = (__bridge id<MTLHeap>)entry.heap;
                if (std::find(next->heaps.begin(), next->heaps.end(), mtlHeap) == next->heaps.end()) {
                    next->ownedHeaps.push_back(mtlHeap);
                    next->heaps.push_back(mtlHeap);
                }
                if (!entry.writable) {
                    continue;
                }
            }
            next->ownedResources.push_back(mtlRes);
            if (entry.writable) {
                next->readWriteResources.push_back(mtlRes);
            } else {
                next->readResources.push_back(mtlRes);
            }
        }

        std::shared_ptr<const ResidencySnapshot> previous;
        {
            std::unique_lock snapLock(snapshotMutex);
            previous          = std::move(residencySnapshot);
            residencySnapshot = std::move(next);
        }
        previous.reset();
    }

    bool MetalBindlessTable::Init(uint32_t maxResources, uint32_t maxSamplers)
    {
        std::lock_guard lock(writeMutex);
        ShutdownLocked();
        if (maxResources == 0u || maxSamplers == 0u) {
            return false;
        }
        if (@available(macOS 13.0, iOS 16.0, *)) {
            @autoreleasepool {
                id<MTLDevice> mtlDevice = (__bridge id<MTLDevice>)device.GetNativeDevice();
                if (mtlDevice == nil) {
                    return false;
                }
                // Bindless handle tables require Metal 3 and ArgumentBuffers Tier 2 hardware.
                if (![mtlDevice supportsFamily:MTLGPUFamilyMetal3] ||
                    mtlDevice.argumentBuffersSupport < MTLArgumentBuffersTier2) {
                    return false;
                }
                const NSUInteger         resBytes = static_cast<NSUInteger>(maxResources) * sizeof(uint64_t);
                const NSUInteger         smpBytes = static_cast<NSUInteger>(maxSamplers) * sizeof(uint64_t);
                const MTLResourceOptions bufOpts  = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeTracked;
                id<MTLBuffer>            resBuf   = [mtlDevice newBufferWithLength:resBytes options:bufOpts];
                id<MTLBuffer>            smpBuf   = [mtlDevice newBufferWithLength:smpBytes options:bufOpts];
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

#if defined(__MAC_15_0) || defined(__IPHONE_18_0)
                if (@available(macOS 15.0, iOS 18.0, *)) {
                    MTLResidencySetDescriptor *setDesc = [[MTLResidencySetDescriptor alloc] init];
                    setDesc.label                      = @"AuroraBindlessResidencySet";
                    setDesc.initialCapacity            = static_cast<NSUInteger>(maxResources + 2u);
                    NSError            *err            = nil;
                    id<MTLResidencySet> set            = [mtlDevice newResidencySetWithDescriptor:setDesc error:&err];
                    if (set != nil) {
                        [set addAllocation:resBuf];
                        [set addAllocation:smpBuf];
                        [set commit];
                        const QueueType targetQueues[] = {QueueType::GRAPHICS, QueueType::COMPUTE};
                        for (const QueueType qType : targetQueues) {
                            if (Queue *q = device.GetQueue(qType)) {
                                id<MTLCommandQueue> mtlQueue = (__bridge id<MTLCommandQueue>)static_cast<MetalQueue *>(q)->GetNativeHandle();
                                if (mtlQueue != nil) {
                                    [mtlQueue addResidencySet:set];
                                }
                            }
                        }
                        residencySet = (__bridge_retained void *)set;
                        residencySetActive.store(true, std::memory_order_release);
                    }
                }
#endif
                RebuildResidencySnapshotLocked();
                return true;
            }
        }
        return false;
    }

    std::variant<FrameError, BindlessHandle> MetalBindlessTable::RegisterImage(Image *image, BindlessResourceKind kind)
    {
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
            std::lock_guard lock(writeMutex);
            if (!initialized || resourceTableBuffer == nullptr) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires Metal 3 and ArgumentBuffers Tier 2"};
            }
            auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(mtlImg->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
            table[handle.index] = tex.gpuResourceID._impl;
            auto &resSlot       = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                RemoveResidencyAllocationLocked(resSlot.resource);
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
                resSlot.resource = nullptr;
            }
            id<MTLResource> res = tex;
            resSlot.resource    = (__bridge_retained void *)res;
            resSlot.heap        = (__bridge void *)[res heap];
            resSlot.writable    = storage;
            resSlot.alive       = true;
            AddResidencyAllocationLocked(resSlot.resource);
            RebuildResidencySnapshotLocked();
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    std::variant<FrameError, BindlessHandle>
    MetalBindlessTable::RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range)
    {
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
            std::lock_guard lock(writeMutex);
            if (!initialized || resourceTableBuffer == nullptr) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires Metal 3 and ArgumentBuffers Tier 2"};
            }
            auto allocated = slots.Allocate(kind, reinterpret_cast<uint64_t>(mtlBuf->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
            table[handle.index] = buf.gpuAddress + offset;
            auto &resSlot       = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                RemoveResidencyAllocationLocked(resSlot.resource);
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
                resSlot.resource = nullptr;
            }
            id<MTLResource> res = buf;
            resSlot.resource    = (__bridge_retained void *)res;
            resSlot.heap        = (__bridge void *)[res heap];
            resSlot.writable    = !uniform;
            resSlot.alive       = true;
            AddResidencyAllocationLocked(resSlot.resource);
            RebuildResidencySnapshotLocked();
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    std::variant<FrameError, BindlessHandle> MetalBindlessTable::RegisterSampler(Sampler *sampler)
    {
        if (!sampler || sampler->GetDevice() != &device) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Bindless sampler belongs to another device or is null"};
        }
        auto *mtlSmp = static_cast<MetalSampler *>(sampler);
        if (@available(macOS 13.0, iOS 16.0, *)) {
            id<MTLSamplerState> smp = (__bridge id<MTLSamplerState>)mtlSmp->GetNativeHandle();
            if (smp == nil) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Metal bindless sampler has no native MTLSamplerState"};
            }
            std::lock_guard lock(writeMutex);
            if (!initialized || samplerTableBuffer == nullptr) {
                return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table requires Metal 3 and ArgumentBuffers Tier 2"};
            }
            auto allocated = slots.Allocate(BindlessResourceKind::SAMPLER, reinterpret_cast<uint64_t>(mtlSmp->GetNativeHandle()));
            if (const auto *err = std::get_if<FrameError>(&allocated)) {
                return *err;
            }
            const auto handle = std::get<BindlessHandle>(allocated);

            auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)samplerTableBuffer contents]);
            table[handle.index] = smp.gpuResourceID._impl;
            return handle;
        }
        return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table unavailable"};
    }

    void MetalBindlessTable::ClearSlotBackingLocked(BindlessHandle handle) noexcept
    {
        if (handle.kind == BindlessResourceKind::SAMPLER) {
            if (samplerTableBuffer != nullptr && handle.index < slots.SamplerCapacity()) {
                auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)samplerTableBuffer contents]);
                table[handle.index] = 0ull;
            }
        } else if (handle.index < residentSlots.size()) {
            if (resourceTableBuffer != nullptr) {
                auto *table         = static_cast<uint64_t *>([(__bridge id<MTLBuffer>)resourceTableBuffer contents]);
                table[handle.index] = 0ull;
            }
            auto &resSlot = residentSlots[handle.index];
            if (resSlot.resource != nullptr) {
                RemoveResidencyAllocationLocked(resSlot.resource);
                (void)(__bridge_transfer id<MTLResource>)resSlot.resource;
                resSlot.resource = nullptr;
            }
            resSlot.heap  = nullptr;
            resSlot.alive = false;
            RebuildResidencySnapshotLocked();
        }
    }

    FrameOperationResult MetalBindlessTable::Unregister(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(writeMutex);
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table is not initialized"};
        }
        const auto freed = slots.Free(handle);
        if (std::holds_alternative<FrameError>(freed)) {
            return freed;
        }
        ClearSlotBackingLocked(handle);
        return FrameOperationComplete{};
    }

    FrameOperationResult MetalBindlessTable::BeginUnregister(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(writeMutex);
        if (!initialized) {
            return FrameError{FrameErrorCode::UNSUPPORTED, "Metal bindless handle table is not initialized"};
        }
        return slots.BeginRetire(handle);
    }

    void MetalBindlessTable::FinishUnregister(BindlessHandle handle) noexcept
    {
        std::lock_guard lock(writeMutex);
        if (!initialized) {
            return;
        }
        ClearSlotBackingLocked(handle);
        slots.FinishRetire(handle.kind, handle.index);
    }

    void MetalBindlessTable::EncodeResidency(void                  *nativeEncoder,
                                             bool                   isRenderEncoder,
                                             std::span<void *const> excludedResources,
                                             bool                   allowResidencySet) const noexcept
    {
        if (nativeEncoder == nullptr) {
            return;
        }
        // Queue-attached MTLResidencySet makes bindless allocations resident without per-encoder traversal.
        if (allowResidencySet && residencySetActive.load(std::memory_order_acquire)) {
            return;
        }

        std::shared_ptr<const ResidencySnapshot> snap;
        {
            std::shared_lock snapLock(snapshotMutex);
            snap = residencySnapshot;
        }
        if (!snap || (snap->heaps.empty() && snap->readResources.empty() && snap->readWriteResources.empty())) {
            return;
        }

        auto isExcluded = [&](__unsafe_unretained id<MTLResource> res) noexcept -> bool {
            void *raw = (__bridge void *)res;
            for (void *ex : excludedResources) {
                if (ex == raw) {
                    return true;
                }
            }
            return false;
        };

        auto emitResources = [&](const std::vector<__unsafe_unretained id<MTLResource>> &src, auto &&emitFn) {
            if (src.empty()) {
                return;
            }
            bool anyExcluded = false;
            if (!excludedResources.empty()) {
                for (__unsafe_unretained id<MTLResource> res : src) {
                    if (isExcluded(res)) {
                        anyExcluded = true;
                        break;
                    }
                }
            }
            if (!anyExcluded) {
                emitFn(src.data(), src.size());
                return;
            }
            constexpr size_t kStackCap = 64u;
            if (src.size() <= kStackCap) {
                __unsafe_unretained id<MTLResource> filtered[kStackCap];
                size_t                              count = 0u;
                for (__unsafe_unretained id<MTLResource> res : src) {
                    if (!isExcluded(res)) {
                        filtered[count++] = res;
                    }
                }
                if (count > 0u) {
                    emitFn(filtered, count);
                }
                return;
            }
            std::vector<__unsafe_unretained id<MTLResource>> filtered;
            filtered.reserve(src.size());
            for (__unsafe_unretained id<MTLResource> res : src) {
                if (!isExcluded(res)) {
                    filtered.push_back(res);
                }
            }
            if (!filtered.empty()) {
                emitFn(filtered.data(), filtered.size());
            }
        };

        if (isRenderEncoder) {
            if (@available(macOS 10.15, iOS 13.0, *)) {
                id<MTLRenderCommandEncoder> enc    = (__bridge id<MTLRenderCommandEncoder>)nativeEncoder;
                const MTLRenderStages       stages = MTLRenderStageVertex | MTLRenderStageFragment;
                if (!snap->heaps.empty()) {
                    [enc useHeaps:snap->heaps.data() count:static_cast<NSUInteger>(snap->heaps.size()) stages:stages];
                }
                emitResources(snap->readResources, [&](const __unsafe_unretained id<MTLResource> *ptrs, size_t count) {
                    [enc useResources:ptrs count:static_cast<NSUInteger>(count) usage:MTLResourceUsageRead stages:stages];
                });
                emitResources(snap->readWriteResources, [&](const __unsafe_unretained id<MTLResource> *ptrs, size_t count) {
                    [enc useResources:ptrs
                                count:static_cast<NSUInteger>(count)
                                usage:(MTLResourceUsageRead | MTLResourceUsageWrite)
                               stages:stages];
                });
            }
        } else {
            id<MTLComputeCommandEncoder> enc = (__bridge id<MTLComputeCommandEncoder>)nativeEncoder;
            if (!snap->heaps.empty()) {
                [enc useHeaps:snap->heaps.data() count:static_cast<NSUInteger>(snap->heaps.size())];
            }
            emitResources(snap->readResources, [&](const __unsafe_unretained id<MTLResource> *ptrs, size_t count) {
                [enc useResources:ptrs count:static_cast<NSUInteger>(count) usage:MTLResourceUsageRead];
            });
            emitResources(snap->readWriteResources, [&](const __unsafe_unretained id<MTLResource> *ptrs, size_t count) {
                [enc useResources:ptrs count:static_cast<NSUInteger>(count) usage:(MTLResourceUsageRead | MTLResourceUsageWrite)];
            });
        }
    }

} // namespace sky::aurora
