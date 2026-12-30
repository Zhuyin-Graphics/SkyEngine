#include "graph/FrameGraphBuilder.h"

#include <algorithm>
#include <aurora/renderer/IRenderFeature.h>
#include <core/environment/Singleton.h>
#include <core/memory/Memory.h>
#include <mutex>
#include <utility>

namespace sky::aurora {
    namespace {
        void ClearFrameGraphDataKeepingCapacity(FrameGraphData &data) noexcept
        {
            data.buffers.clear();
            data.images.clear();
            data.passes.clear();
            data.exports.clear();
            data.imageExports.clear();
            data.shaders.clear();
            data.samplers.clear();
            data.payload.reset();
        }

        size_t FrameGraphDataCapacityScore(const FrameGraphData &data) noexcept
        {
            return data.buffers.capacity() + data.images.capacity() + data.passes.capacity() + data.exports.capacity() +
                   data.imageExports.capacity() + data.shaders.capacity() + data.samplers.capacity();
        }
    } // namespace

    std::shared_ptr<FrozenFrameGraphPool> FrozenFrameGraphPool::Create()
    {
        return std::make_shared<FrozenFrameGraphPool>(CreateTag{});
    }

    FrozenFrameGraphPool::~FrozenFrameGraphPool()
    {
        std::lock_guard lock(mutex);
        for (Slot *slot : freeSlots) {
            delete slot;
        }
        freeSlots.clear();
    }

    void FrozenFrameGraphPool::AcquireData(FrameGraphData &into) noexcept
    {
        ClearFrameGraphDataKeepingCapacity(into);
        std::lock_guard lock(mutex);
        if (freeSlots.empty()) {
            return;
        }
        // Warm cleared slots live at the back; rotate emptied slots to the front for Construct().
        Slot *warm = freeSlots.back();
        if (FrameGraphDataCapacityScore(warm->graph.data) > FrameGraphDataCapacityScore(into)) {
            std::swap(into, warm->graph.data);
            freeSlots.pop_back();
            freeSlots.push_front(warm);
        }
    }

    std::shared_ptr<const FrozenFrameGraph> FrozenFrameGraphPool::Construct(uint64_t id, FrameGraphData &&data) noexcept
    {
        Slot *slot = nullptr;
        {
            std::lock_guard lock(mutex);
            if (!freeSlots.empty()) {
                slot = freeSlots.front();
                freeSlots.pop_front();
                reuseCount.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        if (slot == nullptr) {
            slot = new Slot(id, std::move(data));
            totalAllocations.fetch_add(1u, std::memory_order_relaxed);
        } else {
            slot->graph.id   = id;
            slot->graph.data = std::move(data);
        }
        auto weak = weak_from_this();
        return std::shared_ptr<const FrozenFrameGraph>(&slot->graph, [weak = std::move(weak), slot](const FrozenFrameGraph *) noexcept {
            if (auto locked = weak.lock()) {
                slot->graph.id = 0u;
                ClearFrameGraphDataKeepingCapacity(slot->graph.data);
                locked->ReturnSlot(slot);
            } else {
                delete slot;
            }
        });
    }

    void FrozenFrameGraphPool::ReturnSlot(Slot *slot) noexcept
    {
        if (slot == nullptr) {
            return;
        }
        std::lock_guard lock(mutex);
        if (freeSlots.size() < kMaxPooledSlots) {
            freeSlots.push_back(slot);
            return;
        }
        delete slot;
    }

    size_t FrozenFrameGraphPool::FreeSlotCount() const noexcept
    {
        std::lock_guard lock(mutex);
        return freeSlots.size();
    }

    uint64_t FrozenFrameGraphPool::TotalAllocations() const noexcept
    {
        return totalAllocations.load(std::memory_order_relaxed);
    }

    uint64_t FrozenFrameGraphPool::ReuseCount() const noexcept
    {
        return reuseCount.load(std::memory_order_relaxed);
    }

    class FrameGraphIds : public Singleton<FrameGraphIds> {
    public:
        uint64_t Next()
        {
            std::lock_guard lock(mutex);
            return last == UINT64_MAX ? 0 : ++last;
        }

    private:
        std::mutex mutex;
        uint64_t   last = 0;
    };

#if SKY_ENABLE_RESOURCE_NAME
    const char *FrameGraphBuilder::InternName(const char *name)
    {
        if (!name || !*name)
            return nullptr;
        if (!debugNames)
            debugNames = std::make_shared<std::deque<std::string>>();
        debugNames->emplace_back(name);
        return debugNames->back().c_str();
    }
#endif

    std::variant<FrameError, GraphBufferHandle> FrameGraphBuilder::CreateTransient(Buffer::Descriptor descriptor) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (!descriptor.size || !descriptor.usage)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        if (descriptor.memory != MemoryType::GPU_ONLY)
            return FrameError{FrameErrorCode::UNSUPPORTED};
        if (data.buffers.size() >= MAX_GRAPH_BUFFERS)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};
        if (!id)
            id = FrameGraphIds::Get()->Next();
        if (!id)
            return FrameError{FrameErrorCode::INVALID_STATE};
#if SKY_ENABLE_RESOURCE_NAME
        descriptor.debugName = InternName(descriptor.debugName);
#else
        descriptor.debugName = nullptr;
#endif
        FrameGraphBuffer buffer;
        buffer.size      = descriptor.size;
        buffer.usage     = descriptor.usage;
        buffer.transient = descriptor;
        const GraphBufferHandle handle{id, static_cast<uint32_t>(data.buffers.size())};
        data.buffers.push_back(std::move(buffer));
        return handle;
    }

    std::variant<FrameError, GraphImageHandle> FrameGraphBuilder::CreateTransient(Image::Descriptor descriptor) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (!descriptor.extent.width || !descriptor.extent.height || !descriptor.mipLevels || !descriptor.arrayLayers || !descriptor.usage)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        if (descriptor.memory != MemoryType::GPU_ONLY || descriptor.usage.TestBit(ImageUsageFlagBit::TRANSIENT))
            return FrameError{FrameErrorCode::UNSUPPORTED};
        if (data.images.size() >= MAX_GRAPH_IMAGES)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};
        if (!id)
            id = FrameGraphIds::Get()->Next();
        if (!id)
            return FrameError{FrameErrorCode::INVALID_STATE};
#if SKY_ENABLE_RESOURCE_NAME
        descriptor.debugName = InternName(descriptor.debugName);
#else
        descriptor.debugName = nullptr;
#endif
        FrameGraphImage image;
        image.descriptor = descriptor;
        image.final      = ImageLayout::GENERAL;
        image.transient  = true;
        const GraphImageHandle handle{id, static_cast<uint32_t>(data.images.size())};
        data.images.push_back(std::move(image));
        return handle;
    }

    std::variant<FrameError, GraphBufferHandle> FrameGraphBuilder::Import(BufferHandle     buffer,
                                                                          uint64_t         size,
                                                                          BufferUsageFlags usage,
                                                                          CopyBufferState  initial,
                                                                          CopyBufferState  final,
                                                                          bool             initialized) noexcept
    {
        FrameGraphBuffer entry;
        entry.buffer      = buffer;
        entry.size        = size;
        entry.usage       = usage;
        entry.initial     = initial;
        entry.final       = final;
        entry.initialized = initialized;
        return Import(std::move(entry));
    }

    std::variant<FrameError, GraphBufferHandle> FrameGraphBuilder::Import(FrameGraphBuffer buffer) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (!buffer.buffer.IsValid() || buffer.transient || !buffer.size || !IsValidFrameBufferState(buffer.initial) ||
            !IsValidFrameBufferState(buffer.final))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        std::vector<BufferContentRange> contents;
        if (!buffer.initializedRanges.empty()) {
            auto resolved = ResolveInitializedBufferContents(buffer);
            if (std::holds_alternative<FrameError>(resolved))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid initialized buffer contents"};
            contents = std::move(std::get<std::vector<BufferContentRange>>(resolved));
        }

        if (!id)
            id = FrameGraphIds::Get()->Next();
        if (!id)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (const auto found = importedBufferIndices.find(buffer.buffer); found != importedBufferIndices.end()) {
            const uint32_t i        = found->second;
            const auto    &existing = data.buffers[i];
            if (existing.size != buffer.size || existing.usage != buffer.usage || existing.initial != buffer.initial ||
                existing.final != buffer.final)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            if (existing.initializedRanges.empty() && buffer.initializedRanges.empty()) {
                if (existing.initialized != buffer.initialized)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            } else {
                if (buffer.initialized)
                    contents.push_back({0, buffer.size});
                if (std::get<std::vector<BufferContentRange>>(ResolveInitializedBufferContents(existing)) != contents)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            }
            return GraphBufferHandle{id, i};
        }
        if (data.buffers.size() >= MAX_GRAPH_BUFFERS)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};
        const uint32_t index = static_cast<uint32_t>(data.buffers.size());
        importedBufferIndices.emplace(buffer.buffer, index);
        data.buffers.push_back(std::move(buffer));
        return GraphBufferHandle{id, index};
    }

    std::variant<FrameError, GraphImageHandle> FrameGraphBuilder::Import(FrameGraphImage image) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if ((!image.image.IsValid() && !image.surface.IsValid()) || image.transient)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        if (image.surface.IsValid() && !image.surfaceAcquireSerial)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT};
        const auto contents = ResolveInitializedImageContents(image);
        if (std::holds_alternative<FrameError>(contents))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid initialized image contents"};

        if (!id)
            id = FrameGraphIds::Get()->Next();
        if (!id)
            return FrameError{FrameErrorCode::INVALID_STATE};

        auto checkMatch = [&](uint32_t i) -> std::variant<FrameError, GraphImageHandle> {
            const auto &existing = data.images[i];
            if (existing.image != image.image || existing.surface != image.surface ||
                existing.surfaceAcquireSerial != image.surfaceAcquireSerial || !IsSameImageStorage(existing.descriptor, image.descriptor) ||
                existing.initial != image.initial || existing.final != image.final ||
                std::get<ResolvedImageContents>(ResolveInitializedImageContents(existing)).ranges !=
                    std::get<ResolvedImageContents>(contents).ranges)
                return FrameError{FrameErrorCode::INVALID_ARGUMENT};
            return GraphImageHandle{id, i};
        };

        if (image.image.IsValid()) {
            if (const auto found = importedImageIndices.find(image.image); found != importedImageIndices.end())
                return checkMatch(found->second);
        }
        if (image.surface.IsValid()) {
            if (const auto found = importedSurfaceIndices.find({image.surface, image.surfaceAcquireSerial});
                found != importedSurfaceIndices.end())
                return checkMatch(found->second);
        }

        if (data.images.size() >= MAX_GRAPH_IMAGES)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};
#if SKY_ENABLE_RESOURCE_NAME
        image.descriptor.debugName = InternName(image.descriptor.debugName);
#else
        image.descriptor.debugName = nullptr;
#endif
        const uint32_t index = static_cast<uint32_t>(data.images.size());
        if (image.image.IsValid())
            importedImageIndices.emplace(image.image, index);
        if (image.surface.IsValid())
            importedSurfaceIndices.emplace(SurfaceAcquireKey{image.surface, image.surfaceAcquireSerial}, index);
        data.images.push_back(std::move(image));
        return GraphImageHandle{id, index};
    }

    FrameOperationResult FrameGraphBuilder::RegisterShaderMetadata(ShaderHandle handle, std::shared_ptr<const ShaderReflection> reflection) noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (!handle.IsValid() || !reflection)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Shader metadata requires valid handle and reflection"};
        if (const auto found = shaderMetaIndices.find(handle); found != shaderMetaIndices.end()) {
            const auto &existing = data.shaders[found->second];
            if (existing.reflection.get() != reflection.get() &&
                ShaderReflectionFingerprint(*existing.reflection) != ShaderReflectionFingerprint(*reflection))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Conflicting shader reflection metadata for handle"};
            return FrameOperationComplete{};
        }
        const uint32_t index = static_cast<uint32_t>(data.shaders.size());
        shaderMetaIndices.emplace(handle, index);
        data.shaders.push_back({handle, std::move(reflection)});
        return FrameOperationComplete{};
    }

    FrameOperationResult FrameGraphBuilder::RegisterSamplerMetadata(SamplerHandle handle, const BackendSamplerDesc &descriptor) noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (!handle.IsValid())
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Sampler metadata requires valid handle"};
        if (const auto found = samplerMetaIndices.find(handle); found != samplerMetaIndices.end()) {
            if (!(data.samplers[found->second].desc == descriptor))
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Conflicting sampler metadata for handle"};
            return FrameOperationComplete{};
        }
        const uint32_t index = static_cast<uint32_t>(data.samplers.size());
        samplerMetaIndices.emplace(handle, index);
        data.samplers.push_back({handle, descriptor});
        return FrameOperationComplete{};
    }

    FrameOperationResult FrameGraphBuilder::Copy(BufferCopyPass pass) noexcept
    {
        return Add(pass);
    }

    bool FrameGraphBuilder::CanExtendTailBufferCopy(GraphBufferHandle source,
                                                    GraphBufferHandle destination,
                                                    uint64_t          sourceEnd,
                                                    uint64_t          destinationEnd) const noexcept
    {
        if (sealed || data.passes.empty())
            return false;
        const auto *copy = std::get_if<BufferCopyPass>(&data.passes.back());
        return copy && !copy->sideEffect && copy->source == source && copy->destination == destination &&
               copy->sourceOffset + copy->size == sourceEnd && copy->destinationOffset + copy->size == destinationEnd;
    }

    bool FrameGraphBuilder::TryExtendTailBufferCopy(GraphBufferHandle source,
                                                    GraphBufferHandle destination,
                                                    uint64_t          sourceEnd,
                                                    uint64_t          destinationEnd,
                                                    uint64_t          deltaSize) noexcept
    {
        if (!deltaSize || !CanExtendTailBufferCopy(source, destination, sourceEnd, destinationEnd))
            return false;
        auto &copy = std::get<BufferCopyPass>(data.passes.back());
        copy.size += deltaSize;
        return true;
    }

    FrameOperationResult FrameGraphBuilder::Copy(BufferImageCopyPass pass) noexcept
    {
        return Add(pass);
    }

    FrameOperationResult FrameGraphBuilder::Raster(FrameRasterPass pass) noexcept
    {
        return Add(std::move(pass));
    }

    FrameOperationResult FrameGraphBuilder::Fullscreen(FrameRasterPass pass) noexcept
    {
        if (auto error = ValidateFullscreenPass(pass))
            return std::move(*error);
        return Raster(std::move(pass));
    }

    FrameOperationResult FrameGraphBuilder::Compute(FrameComputePass pass) noexcept
    {
        return Add(std::move(pass));
    }

    FrameOperationResult FrameGraphBuilder::ClearImage(ClearImagePass pass) noexcept
    {
        return Add(std::move(pass));
    }

    FrameOperationResult FrameGraphBuilder::Reset() noexcept
    {
        if (!retired.expired())
            return FrameError{FrameErrorCode::INVALID_STATE, "Frozen graph has active borrowers"};
        ResetKeepingCapacity();
        return FrameOperationComplete{};
    }

    void FrameGraphBuilder::ResetKeepingCapacity(FrozenFrameGraphPool *pool) noexcept
    {
        retired.reset();
        retained.clear();
#if SKY_ENABLE_RESOURCE_NAME
        debugNames.reset();
#endif
        ClearFrameGraphDataKeepingCapacity(data);
        if (pool != nullptr) {
            pool->AcquireData(data);
        }
        importedBufferIndices.clear();
        importedImageIndices.clear();
        importedSurfaceIndices.clear();
        shaderMetaIndices.clear();
        samplerMetaIndices.clear();
        id     = 0;
        sealed = false;
    }

    std::optional<FrameError> FrameGraphBuilder::CheckPassCapacity() const noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (data.passes.size() >= MAX_GRAPH_PASSES)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};
        return {};
    }

    FrameOperationResult FrameGraphBuilder::Add(FrameGraphPass pass) noexcept
    {
        if (const auto error = CheckPassCapacity())
            return *error;
        data.passes.push_back(std::move(pass));
        return FrameOperationComplete{};
    }

    FrameOperationResult FrameGraphBuilder::Export(GraphBufferExport output) noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (data.exports.size() >= MAX_GRAPH_EXPORTS)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};

        data.exports.push_back(output);
        return FrameOperationComplete{};
    }

    FrameOperationResult FrameGraphBuilder::KeepAlive(std::shared_ptr<const void> payload) noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (payload)
            retained.push_back(std::move(payload));
        return FrameOperationComplete{};
    }

    FrameOperationResult FrameGraphBuilder::Export(GraphImageHandle output) noexcept
    {
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};
        if (std::ranges::find(data.imageExports, output) != data.imageExports.end())
            return FrameOperationComplete{};
        if (data.imageExports.size() >= MAX_GRAPH_EXPORTS)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY};

        data.imageExports.push_back(output);
        return FrameOperationComplete{};
    }

    std::variant<FrameError, std::shared_ptr<const FrozenFrameGraph>> FrameGraphBuilder::Freeze(FrozenFrameGraphPool *pool) noexcept
    {
        SKY_MEM_TAG_SCOPE(MemoryTag::AuroraRDG);
        if (sealed)
            return FrameError{FrameErrorCode::INVALID_STATE};

        if (!id)
            id = FrameGraphIds::Get()->Next();
        if (!id)
            return FrameError{FrameErrorCode::INVALID_STATE};
#if SKY_ENABLE_RESOURCE_NAME
        if (debugNames)
            retained.push_back(debugNames);
#endif
        if (!retained.empty())
            data.payload = std::make_shared<const std::vector<std::shared_ptr<const void>>>(std::move(retained));
        auto graph = pool != nullptr ? pool->Construct(id, std::move(data))
                                     : std::make_shared<const FrozenFrameGraph>(id, std::move(data));
        retired    = graph;
        sealed     = true;
        return graph;
    }
} // namespace sky::aurora
