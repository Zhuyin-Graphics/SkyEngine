#include <common/FrameUploadArena.h>

#include <algorithm>
#include <aurora/rhi/Device.h>

namespace sky::aurora {

    namespace {
        constexpr bool IsPowerOfTwoU64(uint64_t v) noexcept
        {
            return v != 0 && (v & (v - 1)) == 0;
        }

        uint64_t AlignUpU64(uint64_t value, uint64_t alignment) noexcept
        {
            const uint64_t mask = alignment - 1;
            if (value > UINT64_MAX - mask)
                return UINT64_MAX;
            return (value + mask) & ~mask;
        }
    } // namespace

    std::variant<FrameError, UploadPage> DeviceUploadPageAllocator::AllocatePage(uint64_t minBytes) noexcept
    {
        if (!minBytes)
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Upload page size must be nonzero"};
        Buffer::Descriptor desc{};
        desc.size   = minBytes;
        desc.usage  = BufferUsageFlagBit::TRANSFER_SRC | BufferUsageFlagBit::UNIFORM | BufferUsageFlagBit::STORAGE |
                      BufferUsageFlagBit::VERTEX | BufferUsageFlagBit::INDEX;
        desc.memory = MemoryType::CPU_TO_GPU;
        BufferPtr buffer(device.CreateBuffer(desc));
        if (!buffer)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Failed to allocate host-visible upload page"};
        uint8_t *mapped = buffer->Map();
        if (!mapped)
            return FrameError{FrameErrorCode::COMPILE_FAILED, "Failed to map host-visible upload page"};
        return UploadPage{std::move(buffer), mapped, minBytes, nextPageId++};
    }

    void DeviceUploadPageAllocator::ReleasePage(UploadPage &page) noexcept
    {
        if (page.buffer && page.mapped)
            page.buffer->UnMap();
        page.mapped   = nullptr;
        page.capacity = 0;
        page.buffer   = {};
    }

    FrameUploadArena::FrameUploadArena(IUploadPageAllocator &allocator, FrameUploadArenaConfig config) noexcept
        : allocator(allocator), config(config)
    {
        this->config.defaultPageBytes = std::max<uint64_t>(this->config.defaultPageBytes, 4096u);
        this->config.maxTotalBytes    = std::max<uint64_t>(this->config.maxTotalBytes, this->config.defaultPageBytes);
    }

    FrameUploadArena::~FrameUploadArena()
    {
        Reset();
    }

    void FrameUploadArena::BeginFrame(uint64_t frameSerial) noexcept
    {
        currentFrame     = frameSerial;
        currentPageIndex = 0;
        frameBytesUsed   = 0;

        for (auto &slot : pages)
            slot.cursor = 0;

        // Reclaim trailing idle pages beyond the first resident warm page.
        while (pages.size() > 1 && config.idleReclaimFrames > 0) {
            const auto &tail = pages.back();
            if (currentFrame >= tail.lastUsedFrame && (currentFrame - tail.lastUsedFrame) >= config.idleReclaimFrames) {
                totalCapacity -= tail.page.capacity;
                UploadPage toRelease = std::move(pages.back().page);
                pages.pop_back();
                allocator.ReleasePage(toRelease);
                ++pageReclaims;
            } else {
                break;
            }
        }
    }

    std::variant<FrameError, FrameUploadSlice> FrameUploadArena::Allocate(uint64_t size, uint64_t alignment) noexcept
    {
        if (!size || !IsPowerOfTwoU64(alignment))
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid upload slice size or alignment"};

        while (currentPageIndex < pages.size()) {
            PageSlot      &slot   = pages[currentPageIndex];
            const uint64_t offset = AlignUpU64(slot.cursor, alignment);
            if (offset != UINT64_MAX && offset <= slot.page.capacity && size <= slot.page.capacity - offset) {
                slot.cursor        = offset + size;
                slot.lastUsedFrame = currentFrame;
                frameBytesUsed += size;
                return FrameUploadSlice{slot.page.buffer.Get(), slot.page.mapped ? slot.page.mapped + offset : nullptr, offset, size,
                                        slot.page.pageId};
            }
            ++currentPageIndex;
        }

        const uint64_t desired = std::max(config.defaultPageBytes, size);
        if (desired > config.maxTotalBytes || totalCapacity > config.maxTotalBytes - desired)
            return FrameError{FrameErrorCode::OUT_OF_MEMORY, "FrameUploadArena byte budget exceeded"};

        auto allocated = allocator.AllocatePage(desired);
        if (const auto *error = std::get_if<FrameError>(&allocated))
            return *error;

        PageSlot slot;
        slot.page          = std::move(std::get<UploadPage>(allocated));
        slot.cursor        = size;
        slot.lastUsedFrame = currentFrame;
        totalCapacity += slot.page.capacity;
        ++pageAllocations;
        frameBytesUsed += size;

        FrameUploadSlice slice{slot.page.buffer.Get(), slot.page.mapped, 0, size, slot.page.pageId};
        pages.push_back(std::move(slot));
        currentPageIndex = pages.size() - 1;
        return slice;
    }

    void FrameUploadArena::Reset() noexcept
    {
        for (auto &slot : pages)
            allocator.ReleasePage(slot.page);
        pages.clear();
        currentPageIndex = 0;
        frameBytesUsed   = 0;
        totalCapacity    = 0;
    }

    FrameUploadArenaStats FrameUploadArena::GetStats() const noexcept
    {
        FrameUploadArenaStats out;
        out.totalPages              = static_cast<uint32_t>(pages.size());
        out.bytesAllocatedThisFrame = frameBytesUsed;
        out.totalCapacityBytes      = totalCapacity;
        out.pageAllocations         = pageAllocations;
        out.pageReclaims            = pageReclaims;
        for (const auto &slot : pages)
            if (slot.cursor > 0)
                ++out.activePages;
        return out;
    }

} // namespace sky::aurora
