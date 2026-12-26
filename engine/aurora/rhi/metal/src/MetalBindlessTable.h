#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/BindlessSlotTable.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

namespace sky::aurora {

    class MetalDevice;
    class Image;
    class Buffer;
    class Sampler;

    // Metal 3 GPU handle table (MTLResourceID / gpuAddress) with tiered residency
    // (MTLResidencySet on macOS 15+/iOS 18+, snapshot MTLHeap/resource lists on older OS).
    class MetalBindlessTable final {
    public:
        explicit MetalBindlessTable(MetalDevice &device);
        ~MetalBindlessTable();

        MetalBindlessTable(const MetalBindlessTable &)            = delete;
        MetalBindlessTable &operator=(const MetalBindlessTable &) = delete;

        bool Init(uint32_t maxResources, uint32_t maxSamplers);
        void Shutdown() noexcept;

        BindlessCapability GetCapability() const noexcept
        {
            return initialized ? BindlessCapability::HANDLE_TABLE : BindlessCapability::NONE;
        }
        bool HasResidencySet() const noexcept
        {
            return residencySetActive.load(std::memory_order_acquire);
        }
        uint32_t MaxResources() const noexcept
        {
            return initialized ? slots.ResourceCapacity() : 0u;
        }
        uint32_t MaxSamplers() const noexcept
        {
            return initialized ? slots.SamplerCapacity() : 0u;
        }
        void *GetResourceTableBuffer() const noexcept
        {
            return resourceTableBuffer;
        }
        void *GetSamplerTableBuffer() const noexcept
        {
            return samplerTableBuffer;
        }

        std::variant<FrameError, BindlessHandle> RegisterImage(Image *image, BindlessResourceKind kind);
        std::variant<FrameError, BindlessHandle> RegisterBuffer(Buffer *buffer, BindlessResourceKind kind, uint64_t offset, uint64_t range);
        std::variant<FrameError, BindlessHandle> RegisterSampler(Sampler *sampler);
        FrameOperationResult                     Unregister(BindlessHandle handle) noexcept;
        FrameOperationResult                     BeginUnregister(BindlessHandle handle) noexcept;
        void                                     FinishUnregister(BindlessHandle handle) noexcept;

        // Declares GPU residency for live bindless resources and heaps, excluding active render attachments.
        void EncodeResidency(void                  *nativeEncoder,
                             bool                   isRenderEncoder,
                             std::span<void *const> excludedResources = {},
                             bool                   allowResidencySet = true) const noexcept;

    private:
        struct ResidencySnapshot;

        void ShutdownLocked() noexcept;
        void ClearSlotBackingLocked(BindlessHandle handle) noexcept;
        void AddResidencyAllocationLocked(void *nativeResource) noexcept;
        void RemoveResidencyAllocationLocked(void *nativeResource) noexcept;
        void RebuildResidencySnapshotLocked() noexcept;

        struct ResidentSlot {
            void *resource = nullptr; // Retained id<MTLResource>
            void *heap     = nullptr; // Borrowed id<MTLHeap> owned by resource
            bool  writable = false;
            bool  alive    = false;
        };

        MetalDevice                             &device;
        BindlessSlotTable                        slots;
        void                                    *resourceTableBuffer = nullptr; // Retained id<MTLBuffer>
        void                                    *samplerTableBuffer  = nullptr; // Retained id<MTLBuffer>
        void                                    *residencySet        = nullptr; // Retained id<MTLResidencySet>
        std::atomic_bool                         residencySetActive{false};
        std::unordered_map<void *, uint32_t>     residencyAllocRefs;
        std::vector<ResidentSlot>                residentSlots;
        bool                                     initialized = false;
        mutable std::mutex                       writeMutex;
        mutable std::shared_mutex                snapshotMutex;
        std::shared_ptr<const ResidencySnapshot> residencySnapshot;
    };

} // namespace sky::aurora
