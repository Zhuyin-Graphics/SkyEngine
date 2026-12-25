#pragma once

#include <aurora/backend/BindlessTypes.h>
#include <aurora/rdg/FrameExecutionTypes.h>
#include <common/BindlessSlotTable.h>

#include <cstdint>
#include <mutex>
#include <span>
#include <variant>
#include <vector>

namespace sky::aurora {

    class MetalDevice;
    class Image;
    class Buffer;
    class Sampler;

    // Metal 3 GPU handle table (MTLResourceID / gpuAddress) with automatic encoder useHeap:/useResource: residency.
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
        uint32_t MaxResources() const noexcept
        {
            return slots.ResourceCapacity();
        }
        uint32_t MaxSamplers() const noexcept
        {
            return slots.SamplerCapacity();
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

        // Declares GPU residency for live bindless resources and heaps, excluding active render attachments.
        void EncodeResidency(void                     *nativeEncoder,
                             bool                      isRenderEncoder,
                             std::span<void *const>    excludedResources = {}) const noexcept;

    private:
        void ShutdownLocked() noexcept;
        struct ResidentSlot {
            void *resource = nullptr; // Retained id<MTLResource>
            void *heap     = nullptr; // Borrowed id<MTLHeap> owned by resource
            bool  writable = false;
            bool  alive    = false;
        };

        MetalDevice              &device;
        BindlessSlotTable         slots;
        void                     *resourceTableBuffer = nullptr; // Retained id<MTLBuffer>
        void                     *samplerTableBuffer  = nullptr; // Retained id<MTLBuffer>
        std::vector<ResidentSlot> residentSlots;
        bool                      initialized = false;
        mutable std::mutex        writeMutex;
    };

} // namespace sky::aurora
