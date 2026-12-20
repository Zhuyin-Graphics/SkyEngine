//
// Created on 2026/09/01.
//

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <utility>

namespace sky {

    // Vector with N inline elements. Spills to aligned heap storage once size exceeds N.
    template <typename T, uint32_t N>
    class SmallVector {
    public:
        using value_type = T;

        SmallVector() = default;

        ~SmallVector()
        {
            Clear();
        }

        SmallVector(SmallVector &&other) noexcept
        {
            MoveFrom(std::move(other));
        }

        SmallVector &operator=(SmallVector &&other) noexcept
        {
            if (this != &other) {
                Clear();
                MoveFrom(std::move(other));
            }
            return *this;
        }

        SmallVector(const SmallVector &)            = delete;
        SmallVector &operator=(const SmallVector &) = delete;

        void push_back(const T &value)
        {
            EnsureCapacity(count + 1);
            new (Element(count)) T(value);
            ++count;
        }

        void push_back(T &&value)
        {
            EnsureCapacity(count + 1);
            new (Element(count)) T(std::move(value));
            ++count;
        }

        template <typename... Args>
        T &emplace_back(Args &&...args)
        {
            EnsureCapacity(count + 1);
            T *slot = new (Element(count)) T(std::forward<Args>(args)...);
            ++count;
            return *slot;
        }

        void reserve(uint32_t required)
        {
            EnsureCapacity(required);
        }

        void clear() noexcept
        {
            for (uint32_t i = 0; i < count; ++i) {
                Element(i)->~T();
            }
            count = 0;
        }

        uint32_t size() const noexcept
        {
            return count;
        }

        uint32_t capacity() const noexcept
        {
            return heap != nullptr ? heapCapacity : N;
        }

        bool empty() const noexcept
        {
            return count == 0;
        }

        T *data() noexcept
        {
            return Element(0);
        }

        const T *data() const noexcept
        {
            return Element(0);
        }

        T &operator[](uint32_t i) noexcept
        {
            return *Element(i);
        }

        const T &operator[](uint32_t i) const noexcept
        {
            return *Element(i);
        }

        T *begin() noexcept
        {
            return Element(0);
        }

        T *end() noexcept
        {
            return Element(count);
        }

        const T *begin() const noexcept
        {
            return Element(0);
        }

        const T *end() const noexcept
        {
            return Element(count);
        }

    private:
        static constexpr bool kOverAligned = alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__;

        static T *AllocateHeap(uint32_t cap)
        {
            const size_t bytes = static_cast<size_t>(cap) * sizeof(T);
            if constexpr (kOverAligned) {
                return static_cast<T *>(::operator new(bytes, std::align_val_t{alignof(T)}));
            } else {
                return static_cast<T *>(::operator new(bytes));
            }
        }

        static void FreeHeap(T *ptr) noexcept
        {
            if (ptr == nullptr) {
                return;
            }
            if constexpr (kOverAligned) {
                ::operator delete(ptr, std::align_val_t{alignof(T)});
            } else {
                ::operator delete(ptr);
            }
        }

        T *Element(uint32_t i) noexcept
        {
            return heap != nullptr ? heap + i : std::launder(reinterpret_cast<T *>(inlineBuffer)) + i;
        }

        const T *Element(uint32_t i) const noexcept
        {
            return heap != nullptr ? heap + i : std::launder(reinterpret_cast<const T *>(inlineBuffer)) + i;
        }

        void EnsureCapacity(uint32_t required)
        {
            const uint32_t currentCap = heap != nullptr ? heapCapacity : N;
            if (required <= currentCap) {
                return;
            }

            uint32_t newCap = currentCap > (std::numeric_limits<uint32_t>::max() / 2u)
                                  ? std::numeric_limits<uint32_t>::max()
                                  : currentCap * 2u;
            if (newCap < required) {
                newCap = required;
            }

            T *oldHeap = heap;
            T *newHeap = AllocateHeap(newCap);
            for (uint32_t i = 0; i < count; ++i) {
                new (newHeap + i) T(std::move(*Element(i)));
                Element(i)->~T();
            }
            heap         = newHeap;
            heapCapacity = newCap;
            FreeHeap(oldHeap);
        }

        void Clear() noexcept
        {
            for (uint32_t i = 0; i < count; ++i) {
                Element(i)->~T();
            }
            if (heap != nullptr) {
                FreeHeap(heap);
                heap         = nullptr;
                heapCapacity = 0;
            }
            count = 0;
        }

        void MoveFrom(SmallVector &&other) noexcept
        {
            if (other.heap != nullptr) {
                heap               = other.heap;
                heapCapacity       = other.heapCapacity;
                count              = other.count;
                other.heap         = nullptr;
                other.heapCapacity = 0;
                other.count        = 0;
            } else {
                for (uint32_t i = 0; i < other.count; ++i) {
                    new (Element(i)) T(std::move(*other.Element(i)));
                    other.Element(i)->~T();
                }
                count       = other.count;
                other.count = 0;
            }
        }

        alignas(T) uint8_t inlineBuffer[N * sizeof(T)]{};
        T       *heap         = nullptr;
        uint32_t heapCapacity = 0;
        uint32_t count        = 0;
    };

} // namespace sky
