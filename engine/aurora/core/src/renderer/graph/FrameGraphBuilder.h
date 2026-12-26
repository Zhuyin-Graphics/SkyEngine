#pragma once

#include <aurora/rdg/FrozenFrameGraph.h>
#include <atomic>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sky::aurora {

    // Context/orchestrator-owned freelist pooling FrozenFrameGraph storage via custom shared_ptr deleter.
    class FrozenFrameGraphPool final : public std::enable_shared_from_this<FrozenFrameGraphPool> {
        struct CreateTag {};

    public:
        static std::shared_ptr<FrozenFrameGraphPool> Create();

        explicit FrozenFrameGraphPool(CreateTag) noexcept {}
        ~FrozenFrameGraphPool();

        FrozenFrameGraphPool(const FrozenFrameGraphPool &)            = delete;
        FrozenFrameGraphPool &operator=(const FrozenFrameGraphPool &) = delete;

        std::shared_ptr<const FrozenFrameGraph> Construct(uint64_t id, FrameGraphData &&data) noexcept;
        void                                    AcquireData(FrameGraphData &into) noexcept;
        size_t                                  FreeSlotCount() const noexcept;
        uint64_t                                TotalAllocations() const noexcept;
        uint64_t                                ReuseCount() const noexcept;

    private:
        struct Slot {
            FrozenFrameGraph graph;
            Slot(uint64_t id, FrameGraphData &&d) noexcept : graph(id, std::move(d)) {}
        };

        void ReturnSlot(Slot *slot) noexcept;

        static constexpr size_t kMaxPooledSlots = 64u;
        mutable std::mutex      mutex;
        std::deque<Slot *>      freeSlots;
        std::atomic<uint64_t>   totalAllocations{0u};
        std::atomic<uint64_t>   reuseCount{0u};
    };

    class FrameGraphBuilder {
    public:
        FrameGraphBuilder() = default;
        uint64_t GetId() const noexcept
        {
            return id;
        }
        uint32_t GetPassCount() const noexcept
        {
            return static_cast<uint32_t>(data.passes.size());
        }
        std::optional<FrameError>        CheckPassCapacity() const noexcept;
        std::optional<Image::Descriptor> GetImageDescriptor(GraphImageHandle image) const noexcept
        {
            if (image.graph != id || image.index >= data.images.size())
                return {};
            return data.images[image.index].descriptor;
        }
        bool IsTransientImage(GraphImageHandle image) const noexcept
        {
            return image.graph == id && image.index < data.images.size() && data.images[image.index].transient;
        }
        std::optional<GraphBufferHandle> FindImportedBuffer(BufferHandle buffer) const noexcept
        {
            if (id == 0u || !buffer.IsValid())
                return {};
            if (const auto it = importedBufferIndices.find(buffer); it != importedBufferIndices.end())
                return GraphBufferHandle{id, it->second};
            return {};
        }
        std::optional<GraphImageHandle> FindImportedImage(ImageHandle image) const noexcept
        {
            if (id == 0u || !image.IsValid())
                return {};
            if (const auto it = importedImageIndices.find(image); it != importedImageIndices.end())
                return GraphImageHandle{id, it->second};
            return {};
        }
        FrameGraphBuilder(const FrameGraphBuilder &)                                     = delete;
        FrameGraphBuilder                          &operator=(const FrameGraphBuilder &) = delete;
        std::variant<FrameError, GraphBufferHandle> Import(BufferHandle     buffer,
                                                           uint64_t         size,
                                                           BufferUsageFlags usage,
                                                           CopyBufferState  initial,
                                                           CopyBufferState  final,
                                                           bool             initialized) noexcept;
        std::variant<FrameError, GraphBufferHandle> Import(FrameGraphBuffer buffer) noexcept;
        std::variant<FrameError, GraphImageHandle>  Import(FrameGraphImage image) noexcept;
        FrameOperationResult                        RegisterShaderMetadata(ShaderHandle handle, std::shared_ptr<const ShaderReflection> reflection) noexcept;
        FrameOperationResult                        RegisterSamplerMetadata(SamplerHandle handle, const BackendSamplerDesc &descriptor) noexcept;
        std::variant<FrameError, GraphBufferHandle> CreateTransient(Buffer::Descriptor descriptor) noexcept;
        std::variant<FrameError, GraphImageHandle>  CreateTransient(Image::Descriptor descriptor) noexcept;
        FrameOperationResult                        Copy(BufferCopyPass pass) noexcept;
        bool                                        CanExtendTailBufferCopy(GraphBufferHandle source,
                                                                            GraphBufferHandle destination,
                                                                            uint64_t          sourceEnd,
                                                                            uint64_t          destinationEnd) const noexcept;
        bool                                        TryExtendTailBufferCopy(GraphBufferHandle source,
                                                                            GraphBufferHandle destination,
                                                                            uint64_t          sourceEnd,
                                                                            uint64_t          destinationEnd,
                                                                            uint64_t          deltaSize) noexcept;
        FrameOperationResult                        Copy(BufferImageCopyPass pass) noexcept;
        FrameOperationResult                        Raster(FrameRasterPass pass) noexcept;
        FrameOperationResult                        Fullscreen(FrameRasterPass pass) noexcept;
        // Compute declarations are validated by Compile; keep buffer/image order stable.
        FrameOperationResult Compute(FrameComputePass pass) noexcept;
        FrameOperationResult ClearImage(ClearImagePass pass) noexcept;
        FrameOperationResult                                              Reset() noexcept;
        void                                                              ResetKeepingCapacity(FrozenFrameGraphPool *pool = nullptr) noexcept;
        FrameOperationResult                                              Export(GraphBufferExport output) noexcept;
        FrameOperationResult                                              Export(GraphImageHandle output) noexcept;
        FrameOperationResult                                              KeepAlive(std::shared_ptr<const void> payload) noexcept;
        std::variant<FrameError, std::shared_ptr<const FrozenFrameGraph>> Freeze(FrozenFrameGraphPool *pool = nullptr) noexcept;

    private:
        struct SurfaceAcquireKey {
            SurfaceHandle surface;
            uint64_t      acquireSerial = 0;
            bool          operator==(const SurfaceAcquireKey &) const noexcept = default;
        };
        struct SurfaceAcquireKeyHash {
            size_t operator()(const SurfaceAcquireKey &k) const noexcept
            {
                const size_t h1 = BackendHandleHash<SurfaceHandleTag>{}(k.surface);
                const size_t h2 = std::hash<uint64_t>{}(k.acquireSerial);
                return h1 ^ (h2 + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2));
            }
        };

        FrameOperationResult Add(FrameGraphPass pass) noexcept;
#if SKY_ENABLE_RESOURCE_NAME
        const char                              *InternName(const char *name);
        std::shared_ptr<std::deque<std::string>> debugNames;
#endif
        uint64_t                                                                    id     = 0;
        bool                                                                        sealed = false;
        FrameGraphData                                                              data;
        std::unordered_map<BufferHandle, uint32_t, BackendHandleHash<BufferHandleTag>>    importedBufferIndices;
        std::unordered_map<ImageHandle, uint32_t, BackendHandleHash<ImageHandleTag>>      importedImageIndices;
        std::unordered_map<SurfaceAcquireKey, uint32_t, SurfaceAcquireKeyHash>            importedSurfaceIndices;
        std::unordered_map<ShaderHandle, uint32_t, BackendHandleHash<ShaderHandleTag>>    shaderMetaIndices;
        std::unordered_map<SamplerHandle, uint32_t, BackendHandleHash<SamplerHandleTag>>  samplerMetaIndices;
        std::weak_ptr<const FrozenFrameGraph>                                       retired;
        std::vector<std::shared_ptr<const void>>                                    retained;
    };
} // namespace sky::aurora
