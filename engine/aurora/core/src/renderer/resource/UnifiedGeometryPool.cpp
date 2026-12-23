#include "resource/UnifiedGeometryPool.h"

#include <algorithm>

namespace sky::aurora {
    namespace {
        uint64_t AlignUpGeometry(uint64_t value, uint32_t alignment) noexcept
        {
            if (alignment <= 1u) {
                return value;
            }
            const uint64_t rem = value % alignment;
            if (rem == 0u) {
                return value;
            }
            const uint64_t add = alignment - rem;
            return value > UINT64_MAX - add ? UINT64_MAX : value + add;
        }
    } // namespace

    UnifiedGeometryPool::UnifiedGeometryPool(IRenderBackend &backend, const UnifiedGeometryPoolConfig &config) : backend(backend), config(config)
    {
        if (this->config.vertexAlignment == 0u) {
            this->config.vertexAlignment = 16u;
        }
        if (this->config.indexAlignment == 0u) {
            this->config.indexAlignment = 4u;
        }
    }

    UnifiedGeometryPool::~UnifiedGeometryPool()
    {
        Shutdown();
    }

    std::variant<FrameError, BufferHandle> UnifiedGeometryPool::CreatePageBuffer(bool isIndex, uint64_t size, const char *debugName)
    {
        BackendBufferDesc desc;
        desc.size      = size;
        desc.usage     = (isIndex ? BufferUsageFlagBit::INDEX : BufferUsageFlagBit::VERTEX) | BufferUsageFlagBit::TRANSFER_DST;
        if (config.enableStorageUsage) {
            desc.usage |= BufferUsageFlagBit::STORAGE;
        }
        desc.memory    = MemoryType::GPU_ONLY;
        desc.debugName = debugName;
        return backend.CreateBuffer(desc);
    }

    std::variant<FrameError, GeometryPoolAllocation> UnifiedGeometryPool::AllocateVertices(uint64_t bytes, uint32_t *outBufferCreates)
    {
        return AllocateFrom(false, bytes, outBufferCreates);
    }

    std::variant<FrameError, GeometryPoolAllocation> UnifiedGeometryPool::AllocateIndices(uint64_t bytes, uint32_t *outBufferCreates)
    {
        return AllocateFrom(true, bytes, outBufferCreates);
    }

    std::variant<FrameError, GeometryPoolAllocation> UnifiedGeometryPool::AllocateFrom(bool isIndex, uint64_t bytes, uint32_t *outBufferCreates)
    {
        if (outBufferCreates) {
            *outBufferCreates = 0u;
        }
        if (shutdownDone) {
            return FrameError{FrameErrorCode::INVALID_STATE, "UnifiedGeometryPool is shut down"};
        }
        if (bytes == 0u) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Geometry allocation requires nonzero size"};
        }

        const uint32_t alignment = isIndex ? config.indexAlignment : config.vertexAlignment;
        const uint64_t pageBytes = isIndex ? config.indexPageBytes : config.vertexPageBytes;
        const uint64_t aligned   = AlignUpGeometry(bytes, alignment);
        if (aligned == UINT64_MAX) {
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Geometry allocation alignment overflow"};
        }

        // Fall back to a dedicated buffer when pooling is disabled or the mesh exceeds the configured page size.
        if (!config.enabled || pageBytes == 0u || aligned > pageBytes) {
            auto created = CreatePageBuffer(isIndex, bytes, isIndex ? "Mesh.DedicatedIB" : "Mesh.DedicatedVB");
            if (const auto *err = std::get_if<FrameError>(&created)) {
                return *err;
            }
            const BufferHandle handle = std::get<BufferHandle>(created);
            dedicatedBuffers.push_back(handle);
            usedBytes += bytes;
            if (outBufferCreates) {
                *outBufferCreates = 1u;
            }
            return GeometryPoolAllocation{handle, UINT32_MAX, 0u, bytes, bytes, isIndex};
        }

        auto &pages = isIndex ? indexPages : vertexPages;

        // Best-fit search across existing live pages to minimize fragmentation.
        uint32_t bestPageIdx  = UINT32_MAX;
        size_t   bestBlockIdx = 0;
        uint64_t bestWaste    = UINT64_MAX;
        for (uint32_t p = 0; p < pages.size(); ++p) {
            const auto &page = pages[p];
            if (!page.buffer.IsValid()) {
                continue;
            }
            for (size_t b = 0; b < page.freeBlocks.size(); ++b) {
                const auto &blk = page.freeBlocks[b];
                if (blk.size >= aligned) {
                    const uint64_t waste = blk.size - aligned;
                    if (waste < bestWaste) {
                        bestWaste    = waste;
                        bestPageIdx  = p;
                        bestBlockIdx = b;
                        if (waste == 0u) {
                            break;
                        }
                    }
                }
            }
            if (bestWaste == 0u) {
                break;
            }
        }

        if (bestPageIdx == UINT32_MAX) {
            auto created = CreatePageBuffer(isIndex, pageBytes, isIndex ? "UnifiedGeometryPool.IndexPage" : "UnifiedGeometryPool.VertexPage");
            if (const auto *err = std::get_if<FrameError>(&created)) {
                return *err;
            }
            const BufferHandle handle = std::get<BufferHandle>(created);
            if (outBufferCreates) {
                *outBufferCreates = 1u;
            }
            // Reuse a previously trimmed empty page slot if one exists so page indices remain compact.
            for (uint32_t p = 0; p < pages.size(); ++p) {
                if (!pages[p].buffer.IsValid()) {
                    bestPageIdx = p;
                    break;
                }
            }
            if (bestPageIdx == UINT32_MAX) {
                bestPageIdx = static_cast<uint32_t>(pages.size());
                pages.emplace_back();
            }
            auto &page      = pages[bestPageIdx];
            page.buffer     = handle;
            page.capacity   = pageBytes;
            page.usedBytes  = 0u;
            page.liveAllocs = 0u;
            page.freeBlocks = {FreeBlock{0u, pageBytes}};
            bestBlockIdx    = 0u;
        }

        auto          &page   = pages[bestPageIdx];
        const uint64_t offset = page.freeBlocks[bestBlockIdx].offset;
        if (page.freeBlocks[bestBlockIdx].size == aligned) {
            page.freeBlocks.erase(page.freeBlocks.begin() + static_cast<ptrdiff_t>(bestBlockIdx));
        } else {
            page.freeBlocks[bestBlockIdx].offset += aligned;
            page.freeBlocks[bestBlockIdx].size -= aligned;
        }
        page.usedBytes += aligned;
        ++page.liveAllocs;
        usedBytes += aligned;

        return GeometryPoolAllocation{page.buffer, bestPageIdx, offset, aligned, bytes, isIndex};
    }

    void UnifiedGeometryPool::ReleaseDedicatedBuffer(BufferHandle handle) noexcept
    {
        const auto it = std::find(dedicatedBuffers.begin(), dedicatedBuffers.end(), handle);
        if (it != dedicatedBuffers.end()) {
            dedicatedBuffers.erase(it);
        }
        if (handle.IsValid()) {
            (void)backend.DestroyBuffer(handle);
        }
    }

    void UnifiedGeometryPool::Free(const GeometryPoolAllocation &alloc) noexcept
    {
        if (!alloc.IsValid() || shutdownDone) {
            return;
        }
        if (!alloc.IsPooled()) {
            if (usedBytes >= alloc.size) {
                usedBytes -= alloc.size;
            } else {
                usedBytes = 0u;
            }
            ReleaseDedicatedBuffer(alloc.buffer);
            return;
        }

        auto &pages = alloc.isIndex ? indexPages : vertexPages;
        if (alloc.pageIndex >= pages.size()) {
            return;
        }
        auto &page = pages[alloc.pageIndex];
        if (!page.buffer.IsValid() || page.buffer != alloc.buffer) {
            return;
        }

        // Insert into sorted free-list and coalesce adjacent left/right neighbors.
        auto it = std::lower_bound(page.freeBlocks.begin(), page.freeBlocks.end(), alloc.offset,
                                   [](const FreeBlock &blk, uint64_t off) { return blk.offset < off; });
        it      = page.freeBlocks.insert(it, FreeBlock{alloc.offset, alloc.size});

        if (it + 1 != page.freeBlocks.end() && it->offset + it->size == (it + 1)->offset) {
            it->size += (it + 1)->size;
            page.freeBlocks.erase(it + 1);
        }
        if (it != page.freeBlocks.begin()) {
            auto prev = it - 1;
            if (prev->offset + prev->size == it->offset) {
                prev->size += it->size;
                page.freeBlocks.erase(it);
            }
        }

        if (page.usedBytes >= alloc.size) {
            page.usedBytes -= alloc.size;
        } else {
            page.usedBytes = 0u;
        }
        if (page.liveAllocs > 0u) {
            --page.liveAllocs;
        }
        if (usedBytes >= alloc.size) {
            usedBytes -= alloc.size;
        } else {
            usedBytes = 0u;
        }
    }

    void UnifiedGeometryPool::ScheduleFree(const GeometryPoolAllocation &alloc, SerialRetirementQueue &retirementQueue, uint64_t retireAfterSerial)
    {
        if (!alloc.IsValid() || shutdownDone) {
            return;
        }
        auto token = aliveToken;
        retirementQueue.Enqueue(retireAfterSerial, [this, token, alloc]() {
            if (!token->load(std::memory_order_acquire)) {
                return;
            }
            Free(alloc);
        });
    }

    uint32_t UnifiedGeometryPool::TrimEmptyPages() noexcept
    {
        uint32_t reclaimed = 0u;
        auto     trimList  = [&](std::vector<Page> &pages) {
            for (auto &page : pages) {
                if (page.buffer.IsValid() && page.liveAllocs == 0u) {
                    (void)backend.DestroyBuffer(page.buffer);
                    page.buffer   = {};
                    page.capacity = 0u;
                    page.usedBytes = 0u;
                    page.freeBlocks.clear();
                    ++reclaimed;
                }
            }
        };
        trimList(vertexPages);
        trimList(indexPages);
        return reclaimed;
    }

    void UnifiedGeometryPool::Shutdown() noexcept
    {
        if (shutdownDone) {
            return;
        }
        shutdownDone = true;
        aliveToken->store(false, std::memory_order_release);
        for (auto &page : vertexPages) {
            if (page.buffer.IsValid()) {
                (void)backend.DestroyBuffer(page.buffer);
                page.buffer = {};
            }
        }
        for (auto &page : indexPages) {
            if (page.buffer.IsValid()) {
                (void)backend.DestroyBuffer(page.buffer);
                page.buffer = {};
            }
        }
        for (const auto &handle : dedicatedBuffers) {
            if (handle.IsValid()) {
                (void)backend.DestroyBuffer(handle);
            }
        }
        vertexPages.clear();
        indexPages.clear();
        dedicatedBuffers.clear();
        usedBytes = 0u;
    }

    uint32_t UnifiedGeometryPool::VertexPageCount() const noexcept
    {
        uint32_t count = 0u;
        for (const auto &page : vertexPages) {
            if (page.buffer.IsValid()) {
                ++count;
            }
        }
        return count;
    }

    uint32_t UnifiedGeometryPool::IndexPageCount() const noexcept
    {
        uint32_t count = 0u;
        for (const auto &page : indexPages) {
            if (page.buffer.IsValid()) {
                ++count;
            }
        }
        return count;
    }

    uint64_t UnifiedGeometryPool::CapacityBytes() const noexcept
    {
        uint64_t total = 0u;
        for (const auto &page : vertexPages) {
            if (page.buffer.IsValid()) {
                total += page.capacity;
            }
        }
        for (const auto &page : indexPages) {
            if (page.buffer.IsValid()) {
                total += page.capacity;
            }
        }
        return total;
    }

    uint32_t UnifiedGeometryPool::FreeBlockCount(bool isIndex, uint32_t pageIndex) const noexcept
    {
        const auto &pages = isIndex ? indexPages : vertexPages;
        if (pageIndex >= pages.size() || !pages[pageIndex].buffer.IsValid()) {
            return 0u;
        }
        return static_cast<uint32_t>(pages[pageIndex].freeBlocks.size());
    }

} // namespace sky::aurora
