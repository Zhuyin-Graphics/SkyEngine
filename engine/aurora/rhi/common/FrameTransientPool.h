//
// Created on 2026/10/16.
//

#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <common/FrameContext.h>
#include <common/TransientHeapPlanner.h>
#include <mutex>
#include <unordered_map>

namespace sky::aurora {
    class Device;

    struct FrameResourceBindings {
        // One lease pins all backing in this plan through GPU retirement; bindings are destroyed first.
        std::shared_ptr<const void> transientLease;
        std::vector<BufferPtr>         buffers;
        std::vector<FrameImageBacking> images;
        // Canonical logical indices identify physical objects; native state is tracked once per backing.
        std::vector<uint32_t>                         bufferBacking, imageBacking;
        // Retained per-subresource native state for pooled transient images (e.g., D3D12_RESOURCE_STATES).
        std::vector<std::shared_ptr<std::vector<uint32_t>>> imageNativeStates;
        std::vector<std::vector<uint32_t>>                  pendingImageNativeStates;
        // Cross-descriptor physical heap aliasing metadata (indexed by logical resource index; UINT32_MAX if standalone/imported).
        std::vector<uint32_t>            bufferHeapIndex, imageHeapIndex;
        std::vector<uint8_t>             bufferHeapAliased, imageHeapAliased;
        std::vector<uint8_t>             memorylessImages;
        std::vector<Image::Descriptor>   effectiveImageDescriptors;
        std::vector<HeapAliasDependency> heapAliasDependencies;
        std::vector<CounterPtr<RefObject>>       objects;
        std::vector<std::shared_ptr<const void>> pins;
        std::shared_ptr<const void>              payload;
        // Per-frame transient memory telemetry captured at Acquire time.
        uint64_t              transientLogicalBytes  = 0;
        uint64_t              transientPhysicalBytes = 0;
        uint32_t              transientHeapBlocks    = 0;
        uint32_t              transientObjectAliases = 0;
        uint32_t              transientHeapAliases   = 0;
        TransientAliasingMode aliasingMode           = TransientAliasingMode::OBJECT;
        void                  CommitNativeStates() noexcept;
        void                  InvalidateNativeStates() noexcept;
    };
    template <class Encoder>
    struct FrameGpuPayload {
        FrameResourceBindings    resources;
        std::unique_ptr<Encoder> encoder;
    };
    struct FrameTransientPoolLimits {
        uint32_t              objects      = 1024;
        uint64_t              bytes        = 256ull * 1024 * 1024;
        TransientAliasingMode aliasingMode = TransientAliasingMode::HEAP;
    };
    struct FrameTransientPoolStats {
        uint64_t              allocations        = 0, reuses = 0, evictions = 0, aliases = 0;
        uint64_t              heapAllocations    = 0, heapReuses = 0, heapEvictions = 0, heapAliases = 0;
        uint64_t              bytes              = 0;
        uint64_t              heapBytes          = 0;
        uint64_t              logicalFrameBytes  = 0;
        uint64_t              physicalFrameBytes = 0;
        uint32_t              objects            = 0, borrowed = 0;
        uint32_t              heapBlocks         = 0, borrowedHeapBlocks = 0;
        TransientAliasingMode aliasingMode       = TransientAliasingMode::HEAP;
        uint64_t              reqCacheHits       = 0;
        uint64_t              reqCacheMisses     = 0;
    };
    struct FrameTransientAcquireHints {
        std::span<const FrameResourceLifetime> bufferLifetimes;
        std::span<const FrameResourceLifetime> imageLifetimes;
        std::span<const uint8_t>               memorylessImages;
        std::span<const uint8_t>               transientInputAttachmentImages;
    };
    class FrameTransientPool final {
    public:
        explicit FrameTransientPool(Device &device, FrameTransientPoolLimits limits = {}) : device(device), limits(limits)
        {
            if (!IsValidTransientAliasingMode(this->limits.aliasingMode))
                this->limits.aliasingMode = TransientAliasingMode::HEAP;
            stats.aliasingMode = this->limits.aliasingMode;
        }
        ~FrameTransientPool() { Reset(); }
        // Called only with the matching successful semantic analysis; this allocates backing, not native access plans.
        std::variant<FrameError, FrameResourceBindings> Acquire(const FrameGraphData             &data,
                                                                const FrameGraphAnalysis         &analysis,
                                                                uint64_t                          deviceEpoch,
                                                                const FrameTransientAcquireHints *hints    = nullptr,
                                                                const ResolvedFrameGraphHandles  *resolved = nullptr);
        FrameTransientPoolStats                         GetStats() const;
        bool                                            SetAliasingMode(TransientAliasingMode mode) noexcept;
        TransientAliasingMode                           GetAliasingMode() const noexcept;
        void                                            Reset();

    private:
        struct Entry {
            Buffer::Descriptor                  bufferDescriptor;
            Image::Descriptor                   imageDescriptor;
            BufferPtr                           buffer;
            ImagePtr                            image;
            uint64_t                            bytes = 0, epoch = 0, lastUsedTick = 0;
            std::weak_ptr<const void>           borrower;
            std::shared_ptr<std::vector<uint32_t>> nativeStates;
        };
        struct PlacedBufferEntry {
            uint64_t           offset = 0;
            Buffer::Descriptor descriptor;
            BufferPtr          buffer;
            uint64_t           lastUsedTick = 0;
        };
        struct PlacedImageEntry {
            uint64_t                               offset = 0;
            Image::Descriptor                      descriptor;
            ImagePtr                               image;
            std::shared_ptr<std::vector<uint32_t>> nativeStates;
            uint64_t                               lastUsedTick = 0;
        };
        struct HeapBlock {
            TransientHeapClass             heapClass      = TransientHeapClass::BUFFER;
            uint32_t                       memoryTypeBits = 0;
            uint64_t                       bytes          = 0;
            uint64_t                       alignment      = 0;
            uint64_t                       epoch          = 0;
            uint64_t                       lastUsedTick   = 0;
            std::weak_ptr<const void>      borrower;
            TransientMemoryHeapPtr         heap;
            std::vector<PlacedBufferEntry> placedBuffers;
            std::vector<PlacedImageEntry>  placedImages;
            static constexpr size_t        MAX_CACHED_PLACED = 64;

            HeapBlock()                            = default;
            HeapBlock(HeapBlock &&) noexcept       = default;
            HeapBlock &operator=(HeapBlock &&) noexcept = default;
            HeapBlock(const HeapBlock &)           = delete;
            HeapBlock &operator=(const HeapBlock &) = delete;
            ~HeapBlock()
            {
                // Destroy placed resources before releasing backing heap memory.
                placedBuffers.clear();
                placedImages.clear();
                heap = {};
            }
        };
        struct RetiredResources {
            std::vector<Entry>                      entries;
            std::vector<std::unique_ptr<HeapBlock>> heapBlocks;
            std::vector<ImagePtr>                   images;
            std::vector<BufferPtr>                  buffers;
        };
        struct BufferReqKey {
            uint64_t   size   = 0;
            uint32_t   usage  = 0;
            MemoryType memory = MemoryType::GPU_ONLY;
            bool       operator==(const BufferReqKey &) const = default;
        };
        struct BufferReqKeyHash {
            size_t operator()(const BufferReqKey &k) const noexcept
            {
                uint64_t h = 14695981039346656037ull;
                h          = (h ^ k.size) * 1099511628211ull;
                h          = (h ^ uint64_t(k.usage)) * 1099511628211ull;
                h          = (h ^ static_cast<uint64_t>(k.memory)) * 1099511628211ull;
                return static_cast<size_t>(h);
            }
        };
        struct ImageReqKey {
            ImageType   imageType   = ImageType::IMAGE_2D;
            PixelFormat format      = PixelFormat::UNDEFINED;
            uint32_t    width       = 0;
            uint32_t    height      = 0;
            uint32_t    depth       = 0;
            uint32_t    mipLevels   = 0;
            uint32_t    arrayLayers = 0;
            SampleCount samples     = SampleCount::X1;
            uint32_t    usage       = 0;
            uint32_t    viewUsage   = 0;
            MemoryType  memory      = MemoryType::GPU_ONLY;
            bool        operator==(const ImageReqKey &) const = default;
        };
        struct ImageReqKeyHash {
            size_t operator()(const ImageReqKey &k) const noexcept
            {
                uint64_t h = 14695981039346656037ull;
                auto     mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
                mix((uint64_t(k.imageType) << 32u) | uint64_t(k.format));
                mix((uint64_t(k.width) << 32u) | k.height);
                mix((uint64_t(k.depth) << 32u) | (uint64_t(k.mipLevels) << 16u) | k.arrayLayers);
                mix((uint64_t(k.samples) << 40u) | (uint64_t(k.usage) << 8u) | uint64_t(k.memory));
                mix(k.viewUsage);
                return static_cast<size_t>(h);
            }
        };
        TransientMemoryRequirements             QueryBufferRequirements(const Buffer::Descriptor &desc, uint64_t epoch);
        TransientMemoryRequirements             QueryImageRequirements(const Image::Descriptor &desc, uint64_t epoch);
        bool                                    MakeRoom(uint64_t bytes, uint64_t epoch, RetiredResources &retired);
        Device                                 &device;
        FrameTransientPoolLimits                limits;
        mutable std::mutex                      mutex;
        std::vector<Entry>                      entries;
        std::vector<std::unique_ptr<HeapBlock>> heapBlocks;
        FrameTransientPoolStats                 stats;
        uint64_t                                useTick         = 0;
        uint64_t                                reservedBytes   = 0;
        uint32_t                                reservedObjects = 0;
        uint64_t                                reqCacheEpoch   = 0;
        std::unordered_map<BufferReqKey, TransientMemoryRequirements, BufferReqKeyHash> bufferReqCache;
        std::unordered_map<ImageReqKey, TransientMemoryRequirements, ImageReqKeyHash>   imageReqCache;
    };
} // namespace sky::aurora
