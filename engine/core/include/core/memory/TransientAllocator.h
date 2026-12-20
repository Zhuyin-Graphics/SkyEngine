//
// Created by blues on 2026/2/20.
//

#pragma once

#include <core/memory/LinearStorage.h>
#include <core/platform/Platform.h>

#include <cstdlib>
#include <limits>
#include <list>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace sky {

    // Frame-scoped bump allocator backed by LinearStorage; bulk-reclaimed via Reset/Rewind.
    class TransientAllocator {
    public:
        explicit TransientAllocator(size_t blockSize = 64 * 1024)
            : storage(blockSize) {}

        explicit TransientAllocator(LinearStorage &external) noexcept
            : storage()
            , externalStorage(&external) {}

        ~TransientAllocator() = default;

        TransientAllocator(const TransientAllocator &)            = delete;
        TransientAllocator &operator=(const TransientAllocator &) = delete;

        void *Allocate(size_t size, size_t alignment = alignof(std::max_align_t)) noexcept
        {
            return GetStorage().Allocate(size, alignment);
        }

        void Deallocate(void * /*ptr*/, size_t /*size*/) noexcept {}

        void Reset() noexcept { GetStorage().Reset(); }
        void Shrink() noexcept { GetStorage().Shrink(); }

        size_t GetCurrentUsedSize() const noexcept { return GetStorage().GetCurrentUsedSize(); }

        using Mark = LinearStorage::Mark;

        Mark GetMark() const noexcept { return GetStorage().GetMark(); }
        void Rewind(const Mark &mark) noexcept { GetStorage().Rewind(mark); }

        LinearStorage       &GetStorage() noexcept { return externalStorage != nullptr ? *externalStorage : storage; }
        const LinearStorage &GetStorage() const noexcept { return externalStorage != nullptr ? *externalStorage : storage; }

    private:
        LinearStorage  storage;
        LinearStorage *externalStorage = nullptr;
    };

    // No-throw STL allocator adapter delegating to TransientAllocator.
    // The TransientAllocator must outlive all containers and not be Reset while they are active.
    template <typename T>
    class TransientStdAllocator {
    public:
        using value_type                             = T;
        using size_type                              = std::size_t;
        using difference_type                        = std::ptrdiff_t;
        using propagate_on_container_move_assignment = std::true_type;
        using is_always_equal                        = std::false_type;

        explicit TransientStdAllocator(TransientAllocator &alloc) noexcept
            : allocator(&alloc) {}

        template <typename U>
        TransientStdAllocator(const TransientStdAllocator<U> &other) noexcept // NOLINT
            : allocator(other.GetAllocator()) {}

        T *allocate(size_type n) noexcept
        {
            if (n > std::numeric_limits<size_type>::max() / sizeof(T)) {
                SKY_UNEXPECTED;
                std::abort();
            }
            auto *ptr = static_cast<T *>(allocator->Allocate(n * sizeof(T), alignof(T)));
            if (ptr == nullptr) {
                SKY_UNEXPECTED;
                std::abort();
            }
            return ptr;
        }

        void deallocate(T *ptr, size_type n) noexcept
        {
            allocator->Deallocate(ptr, n * sizeof(T));
        }

        TransientAllocator *GetAllocator() const noexcept { return allocator; }

    private:
        TransientAllocator *allocator;
    };

    template <typename T, typename U>
    bool operator==(const TransientStdAllocator<T> &a, const TransientStdAllocator<U> &b) noexcept
    {
        return a.GetAllocator() == b.GetAllocator();
    }

    template <typename T, typename U>
    bool operator!=(const TransientStdAllocator<T> &a, const TransientStdAllocator<U> &b) noexcept
    {
        return !(a == b);
    }

    template <typename T>
    using TransientVector = std::vector<T, TransientStdAllocator<T>>;

    template <typename T>
    using TransientList = std::list<T, TransientStdAllocator<T>>;

    using TransientString = std::basic_string<char, std::char_traits<char>, TransientStdAllocator<char>>;

    template <typename K, typename V, typename Hash = std::hash<K>, typename KeyEq = std::equal_to<K>>
    using TransientHashMap = std::unordered_map<K, V, Hash, KeyEq, TransientStdAllocator<std::pair<const K, V>>>;

    template <typename T>
    TransientVector<T> MakeTransientVector(TransientAllocator &alloc)
    {
        return TransientVector<T>{TransientStdAllocator<T>{alloc}};
    }

    template <typename T>
    TransientList<T> MakeTransientList(TransientAllocator &alloc)
    {
        return TransientList<T>{TransientStdAllocator<T>{alloc}};
    }

    inline TransientString MakeTransientString(TransientAllocator &alloc)
    {
        return TransientString{TransientStdAllocator<char>{alloc}};
    }

    template <typename K, typename V, typename Hash = std::hash<K>, typename KeyEq = std::equal_to<K>>
    TransientHashMap<K, V, Hash, KeyEq> MakeTransientHashMap(TransientAllocator &alloc)
    {
        return TransientHashMap<K, V, Hash, KeyEq>{
            0, Hash{}, KeyEq{}, TransientStdAllocator<std::pair<const K, V>>{alloc}};
    }

} // namespace sky
