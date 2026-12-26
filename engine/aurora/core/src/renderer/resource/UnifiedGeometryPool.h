#pragma once

#include <aurora/backend/IRenderBackend.h>
#include <aurora/renderer/RenderResourceHandles.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct GeometryPoolAllocation {
        BufferHandle buffer;
        uint32_t     pageIndex = UINT32_MAX; // UINT32_MAX indicates a dedicated overflow buffer.
        uint64_t     offset    = 0;
        uint64_t     size      = 0; // Aligned byte span in page (or exact size if dedicated).
        uint64_t     dataSize  = 0; // Exact requested mesh byte length.
        bool         isIndex   = false;

        constexpr bool IsValid() const noexcept
        {
            return buffer.IsValid() && size > 0u;
        }
        constexpr bool IsPooled() const noexcept
        {
            return pageIndex != UINT32_MAX;
        }
    };

    // Large-page coalescing free-list sub-allocator for static mesh vertex and index buffers.
    // Coordinator single-writer; retired sub-ranges coalesce only after their RetireSet completes.
    class UnifiedGeometryPool final {
    public:
        UnifiedGeometryPool(IRenderBackend &backend, const UnifiedGeometryPoolConfig &config = {});
        ~UnifiedGeometryPool();

        UnifiedGeometryPool(const UnifiedGeometryPool &)            = delete;
        UnifiedGeometryPool &operator=(const UnifiedGeometryPool &) = delete;

        std::variant<FrameError, GeometryPoolAllocation> AllocateVertices(uint64_t bytes, uint32_t *outBufferCreates = nullptr);
        std::variant<FrameError, GeometryPoolAllocation> AllocateIndices(uint64_t bytes, uint32_t *outBufferCreates = nullptr);

        void     Free(const GeometryPoolAllocation &alloc);
        void     ScheduleFree(const GeometryPoolAllocation &alloc, RetireSet retireSet);
        uint32_t TrimEmptyPages() noexcept;
        void     Shutdown(bool backendIsIdle = true) noexcept;

        uint32_t VertexPageCount() const noexcept;
        uint32_t IndexPageCount() const noexcept;
        uint32_t DedicatedBufferCount() const noexcept;
        uint64_t CapacityBytes() const noexcept;
        uint64_t UsedBytes() const noexcept;
        uint32_t FreeBlockCount(bool isIndex, uint32_t pageIndex) const noexcept;

    private:
        struct FreeBlock {
            uint64_t offset = 0;
            uint64_t size   = 0;
        };

        struct Page {
            BufferHandle           buffer;
            uint64_t               capacity   = 0;
            uint64_t               usedBytes  = 0;
            uint32_t               liveAllocs = 0;
            std::vector<FreeBlock> freeBlocks;
        };

        struct DedicatedBuffer {
            BufferHandle handle;
            uint64_t     size = 0;
        };

        struct RetireGate {
            std::mutex mutex;
            bool       alive = true;
        };

        std::variant<FrameError, GeometryPoolAllocation> AllocateFrom(bool isIndex, uint64_t bytes, uint32_t *outBufferCreates);
        std::variant<FrameError, BufferHandle>           CreatePageBuffer(bool isIndex, uint64_t size, const char *debugName);
        uint64_t                                         ReleaseDedicatedBuffer(BufferHandle handle) noexcept;

        IRenderBackend                    &backend;
        UnifiedGeometryPoolConfig          config;
        mutable std::mutex                 poolMutex;
        std::vector<Page>                  vertexPages;
        std::vector<Page>                  indexPages;
        std::vector<DedicatedBuffer>       dedicatedBuffers;
        uint64_t                    usedBytes    = 0;
        bool                        shutdownDone = false;
        std::shared_ptr<RetireGate> retireGate   = std::make_shared<RetireGate>();
    };

} // namespace sky::aurora
