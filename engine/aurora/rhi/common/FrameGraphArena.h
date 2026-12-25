#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace sky::aurora {

    // Paged linear CPU arena with O(1) frame reset; only trivially destructible payloads belong here.
    class FrameGraphArena final {
    public:
        static constexpr size_t DEFAULT_BLOCK_BYTES = 64u * 1024u;

        explicit FrameGraphArena(size_t defaultBlockBytes = DEFAULT_BLOCK_BYTES, size_t maxRetainedBlocks = 16) noexcept;
        ~FrameGraphArena() = default;

        FrameGraphArena(const FrameGraphArena &)            = delete;
        FrameGraphArena &operator=(const FrameGraphArena &) = delete;
        FrameGraphArena(FrameGraphArena &&) noexcept        = default;
        FrameGraphArena &operator=(FrameGraphArena &&) noexcept = default;

        void *Allocate(size_t bytes, size_t alignment = alignof(std::max_align_t)) noexcept;

        template <class T, class... Args>
        T *Construct(Args &&...args) noexcept
        {
            static_assert(std::is_trivially_destructible_v<T>, "FrameGraphArena requires trivially destructible types");
            void *mem = Allocate(sizeof(T), alignof(T));
            if (!mem)
                return nullptr;
            return ::new (mem) T(std::forward<Args>(args)...);
        }

        template <class T>
        std::span<T> AllocateArray(size_t count) noexcept
        {
            static_assert(std::is_trivially_destructible_v<T>, "FrameGraphArena requires trivially destructible types");
            if (!count || count > SIZE_MAX / sizeof(T))
                return {};
            void *mem = Allocate(count * sizeof(T), alignof(T));
            if (!mem)
                return {};
            T *ptr = static_cast<T *>(mem);
            for (size_t i = 0; i < count; ++i)
                ::new (ptr + i) T{};
            return {ptr, count};
        }

        std::string_view CopyString(std::string_view text) noexcept;

        void Reset() noexcept;
        void ReleaseAll() noexcept;

        size_t BytesUsed() const noexcept
        {
            return bytesUsed;
        }
        size_t Capacity() const noexcept
        {
            return totalCapacity;
        }
        size_t PageCount() const noexcept
        {
            return pages.size();
        }

    private:
        struct Page {
            std::unique_ptr<uint8_t[]> storage;
            size_t                     capacity = 0;
            size_t                     cursor   = 0;
        };

        bool   Grow(size_t minBytes) noexcept;
        size_t blockBytes        = DEFAULT_BLOCK_BYTES;
        size_t maxRetainedBlocks = 16;
        size_t activePage        = 0;
        size_t bytesUsed         = 0;
        size_t totalCapacity     = 0;
        std::vector<Page> pages;
    };

} // namespace sky::aurora
