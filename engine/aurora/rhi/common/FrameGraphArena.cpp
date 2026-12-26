#include <common/FrameGraphArena.h>

#include <algorithm>
#include <cstring>

namespace sky::aurora {

    namespace {
        constexpr bool IsPowerOfTwo(size_t v) noexcept
        {
            return v != 0 && (v & (v - 1)) == 0;
        }

        size_t AlignUp(size_t value, size_t alignment) noexcept
        {
            const size_t mask = alignment - 1;
            if (value > SIZE_MAX - mask)
                return SIZE_MAX;
            return (value + mask) & ~mask;
        }
    } // namespace

    FrameGraphArena::FrameGraphArena(size_t defaultBlockBytes, size_t maxRetained) noexcept
        : blockBytes(std::max<size_t>(defaultBlockBytes, 4096u)), maxRetainedBlocks(std::max<size_t>(maxRetained, 1u))
    {
    }

    bool FrameGraphArena::Grow(size_t minBytes) noexcept
    {
        const size_t allocSize = std::max(blockBytes, minBytes);
        std::unique_ptr<uint8_t[]> mem(new (std::nothrow) uint8_t[allocSize]);
        if (!mem)
            return false;
        pages.push_back(Page{std::move(mem), allocSize, 0});
        totalCapacity += allocSize;
        activePage = pages.size() - 1;
        return true;
    }

    void *FrameGraphArena::Allocate(size_t bytes, size_t alignment) noexcept
    {
        if (!bytes || !IsPowerOfTwo(alignment))
            return nullptr;
        const size_t effectiveAlign = std::max<size_t>(alignment, alignof(void *));
        while (activePage < pages.size()) {
            Page        &page    = pages[activePage];
            const size_t base    = reinterpret_cast<uintptr_t>(page.storage.get());
            const size_t curAddr = base + page.cursor;
            const size_t aligned = AlignUp(curAddr, effectiveAlign);
            if (aligned != SIZE_MAX) {
                const size_t offset = aligned - base;
                if (offset <= page.capacity && bytes <= page.capacity - offset) {
                    page.cursor = offset + bytes;
                    bytesUsed += bytes;
                    return page.storage.get() + offset;
                }
            }
            ++activePage;
        }
        const size_t minNeeded = bytes <= SIZE_MAX - effectiveAlign ? bytes + effectiveAlign : SIZE_MAX;
        if (minNeeded == SIZE_MAX || !Grow(minNeeded))
            return nullptr;
        Page        &page    = pages[activePage];
        const size_t base    = reinterpret_cast<uintptr_t>(page.storage.get());
        const size_t aligned = AlignUp(base, effectiveAlign);
        const size_t offset  = aligned - base;
        if (offset > page.capacity || bytes > page.capacity - offset)
            return nullptr;
        page.cursor = offset + bytes;
        bytesUsed += bytes;
        return page.storage.get() + offset;
    }

    std::string_view FrameGraphArena::CopyString(std::string_view text) noexcept
    {
        char *dst = static_cast<char *>(Allocate(text.size() + 1, alignof(char)));
        if (!dst)
            return {};
        if (!text.empty())
            std::memcpy(dst, text.data(), text.size());
        dst[text.size()] = '\0';
        return {dst, text.size()};
    }

    void FrameGraphArena::Reset() noexcept
    {
        // Trim excess blocks above the retention cap while keeping regular working pages warm.
        while (pages.size() > maxRetainedBlocks) {
            totalCapacity -= pages.back().capacity;
            pages.pop_back();
        }
        for (auto &page : pages)
            page.cursor = 0;
        activePage = 0;
        bytesUsed  = 0;
    }

    void FrameGraphArena::ReleaseAll() noexcept
    {
        pages.clear();
        activePage    = 0;
        bytesUsed     = 0;
        totalCapacity = 0;
    }

} // namespace sky::aurora
