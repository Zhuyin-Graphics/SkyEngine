#pragma once

#include <aurora/rdg/FrameExecutionTypes.h>
#include <aurora/rhi/Buffer.h>

#include <cstdint>
#include <variant>
#include <vector>

namespace sky::aurora {

    class Device;

    struct UploadPage {
        BufferPtr buffer;
        uint8_t  *mapped   = nullptr;
        uint64_t  capacity = 0;
        uint64_t  pageId   = 0;
    };

    class IUploadPageAllocator {
    public:
        virtual ~IUploadPageAllocator()                                                       = default;
        virtual std::variant<FrameError, UploadPage> AllocatePage(uint64_t minBytes) noexcept = 0;
        virtual void                                 ReleasePage(UploadPage &page) noexcept   = 0;
    };

    class DeviceUploadPageAllocator final : public IUploadPageAllocator {
    public:
        explicit DeviceUploadPageAllocator(Device &device) noexcept : device(device) {}
        std::variant<FrameError, UploadPage> AllocatePage(uint64_t minBytes) noexcept override;
        void                                 ReleasePage(UploadPage &page) noexcept override;

    private:
        Device  &device;
        uint64_t nextPageId = 1;
    };

    struct FrameUploadArenaConfig {
        uint64_t defaultPageBytes  = 4ull * 1024 * 1024;
        uint64_t maxTotalBytes     = 128ull * 1024 * 1024;
        uint32_t idleReclaimFrames = 8;
    };

    struct FrameUploadSlice {
        Buffer  *buffer = nullptr;
        uint8_t *cpuPtr = nullptr;
        uint64_t offset = 0;
        uint64_t size   = 0;
        uint64_t pageId = 0;
    };

    struct FrameUploadArenaStats {
        uint32_t activePages             = 0;
        uint32_t totalPages              = 0;
        uint64_t bytesAllocatedThisFrame = 0;
        uint64_t totalCapacityBytes      = 0;
        uint64_t pageAllocations         = 0;
        uint64_t pageReclaims            = 0;
    };

    // Paged host-visible upload ring that expands on demand and reclaims idle trailing pages.
    class FrameUploadArena final {
    public:
        FrameUploadArena(IUploadPageAllocator &allocator, FrameUploadArenaConfig config = {}) noexcept;
        ~FrameUploadArena();

        FrameUploadArena(const FrameUploadArena &)            = delete;
        FrameUploadArena &operator=(const FrameUploadArena &) = delete;

        void BeginFrame(uint64_t frameSerial) noexcept;
        std::variant<FrameError, FrameUploadSlice> Allocate(uint64_t size, uint64_t alignment = 256) noexcept;
        void Reset() noexcept;

        FrameUploadArenaStats GetStats() const noexcept;

    private:
        struct PageSlot {
            UploadPage page;
            uint64_t   cursor        = 0;
            uint64_t   lastUsedFrame = 0;
        };

        IUploadPageAllocator  &allocator;
        FrameUploadArenaConfig config;
        std::vector<PageSlot>  pages;
        size_t                 currentPageIndex = 0;
        uint64_t               currentFrame     = 0;
        uint64_t               frameBytesUsed   = 0;
        uint64_t               totalCapacity    = 0;
        uint64_t               pageAllocations  = 0;
        uint64_t               pageReclaims     = 0;
    };

} // namespace sky::aurora
