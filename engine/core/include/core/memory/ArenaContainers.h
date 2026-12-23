//
// Created on 2026/12/20.
//

#pragma once

#include <core/memory/RingFrameAllocator.h>
#include <core/memory/ScratchArena.h>
#include <core/platform/Platform.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace sky {

    // Zero-virtual, no-throw STL allocator adapter bound directly to a concrete bump arena.
    template <typename T, typename ArenaT>
    class ArenaStdAllocator {
    public:
        using value_type                             = T;
        using size_type                              = std::size_t;
        using difference_type                        = std::ptrdiff_t;
        using propagate_on_container_move_assignment = std::true_type;
        using is_always_equal                        = std::false_type;

        explicit ArenaStdAllocator(ArenaT *inArena) noexcept
            : arena(inArena)
        {
        }

        explicit ArenaStdAllocator(ArenaT &inArena) noexcept
            : arena(&inArena)
        {
        }

        template <typename U>
        ArenaStdAllocator(const ArenaStdAllocator<U, ArenaT> &other) noexcept // NOLINT
            : arena(other.GetArena())
        {
        }

        T *allocate(size_type n) noexcept
        {
            if (n > (SIZE_MAX / sizeof(T))) {
                SKY_UNEXPECTED;
                std::abort();
            }
            void *ptr = arena->Allocate(n * sizeof(T), alignof(T));
            if (ptr == nullptr) {
                SKY_UNEXPECTED;
                std::abort();
            }
            return static_cast<T *>(ptr);
        }

        void deallocate(T * /*ptr*/, size_type /*n*/) noexcept
        {
        }

        ArenaT *GetArena() const noexcept
        {
            return arena;
        }

    private:
        ArenaT *arena = nullptr;
    };

    template <typename T, typename U, typename ArenaT>
    bool operator==(const ArenaStdAllocator<T, ArenaT> &a, const ArenaStdAllocator<U, ArenaT> &b) noexcept
    {
        return a.GetArena() == b.GetArena();
    }

    template <typename T, typename U, typename ArenaT>
    bool operator!=(const ArenaStdAllocator<T, ArenaT> &a, const ArenaStdAllocator<U, ArenaT> &b) noexcept
    {
        return !(a == b);
    }

    template <typename T>
    class FrameEpochAllocator {
    public:
        using value_type                             = T;
        using size_type                              = std::size_t;
        using difference_type                        = std::ptrdiff_t;
        using propagate_on_container_move_assignment = std::true_type;
        using is_always_equal                        = std::false_type;

        FrameEpochAllocator(RingFrameAllocator &inAllocator, uint64_t inEpoch) noexcept
            : allocator(&inAllocator)
            , epoch(inEpoch)
        {
        }

        template <typename U>
        FrameEpochAllocator(const FrameEpochAllocator<U> &other) noexcept // NOLINT
            : allocator(other.GetAllocator())
            , epoch(other.GetEpoch())
        {
        }

        T *allocate(size_type n) noexcept
        {
            if (n > (SIZE_MAX / sizeof(T))) {
                SKY_UNEXPECTED;
                std::abort();
            }
            void *ptr = allocator->Allocate(epoch, n * sizeof(T), alignof(T));
            if (ptr == nullptr) {
                SKY_UNEXPECTED;
                std::abort();
            }
            return static_cast<T *>(ptr);
        }

        void deallocate(T * /*ptr*/, size_type /*n*/) noexcept
        {
        }

        RingFrameAllocator *GetAllocator() const noexcept
        {
            return allocator;
        }

        uint64_t GetEpoch() const noexcept
        {
            return epoch;
        }

    private:
        RingFrameAllocator *allocator = nullptr;
        uint64_t            epoch     = 0;
    };

    template <typename T, typename U>
    bool operator==(const FrameEpochAllocator<T> &a, const FrameEpochAllocator<U> &b) noexcept
    {
        return a.GetAllocator() == b.GetAllocator() && a.GetEpoch() == b.GetEpoch();
    }

    template <typename T, typename U>
    bool operator!=(const FrameEpochAllocator<T> &a, const FrameEpochAllocator<U> &b) noexcept
    {
        return !(a == b);
    }

    template <typename T>
    using ScratchVector = std::vector<T, ArenaStdAllocator<T, ScratchArena>>;

    using ScratchString = std::basic_string<char, std::char_traits<char>, ArenaStdAllocator<char, ScratchArena>>;

    template <typename K, typename V, typename Hash = std::hash<K>, typename KeyEq = std::equal_to<K>>
    using ScratchHashMap = std::unordered_map<K, V, Hash, KeyEq, ArenaStdAllocator<std::pair<const K, V>, ScratchArena>>;

    template <typename T>
    using FrameVector = std::vector<T, FrameEpochAllocator<T>>;

    using FrameString = std::basic_string<char, std::char_traits<char>, FrameEpochAllocator<char>>;

    template <typename T>
    ScratchVector<T> MakeScratchVector(ScratchArena &arena)
    {
        return ScratchVector<T>{ArenaStdAllocator<T, ScratchArena>{arena}};
    }

    template <typename T>
    ScratchVector<T> MakeScratchVector(ScratchScope &scope)
    {
        return MakeScratchVector<T>(scope.Arena());
    }

    inline ScratchString MakeScratchString(ScratchArena &arena)
    {
        return ScratchString{ArenaStdAllocator<char, ScratchArena>{arena}};
    }

    inline ScratchString MakeScratchString(ScratchScope &scope)
    {
        return MakeScratchString(scope.Arena());
    }

    template <typename K, typename V, typename Hash = std::hash<K>, typename KeyEq = std::equal_to<K>>
    ScratchHashMap<K, V, Hash, KeyEq> MakeScratchHashMap(ScratchArena &arena)
    {
        return ScratchHashMap<K, V, Hash, KeyEq>{
            0, Hash{}, KeyEq{}, ArenaStdAllocator<std::pair<const K, V>, ScratchArena>{arena}};
    }

    template <typename K, typename V, typename Hash = std::hash<K>, typename KeyEq = std::equal_to<K>>
    ScratchHashMap<K, V, Hash, KeyEq> MakeScratchHashMap(ScratchScope &scope)
    {
        return MakeScratchHashMap<K, V, Hash, KeyEq>(scope.Arena());
    }

    template <typename T>
    FrameVector<T> MakeFrameVector(RingFrameAllocator &alloc, uint64_t epoch)
    {
        return FrameVector<T>{FrameEpochAllocator<T>{alloc, epoch}};
    }

    inline FrameString MakeFrameString(RingFrameAllocator &alloc, uint64_t epoch)
    {
        return FrameString{FrameEpochAllocator<char>{alloc, epoch}};
    }

} // namespace sky
