//
// Created by blues on 2024/4/19.
//

#include <core/memory/Allocator.h>
#include <core/platform/Platform.h>

#include <algorithm>

namespace sky {

    SystemAllocator::SystemAllocator() = default;

    void *SystemAllocator::Allocate(size_t size, size_t alignment) noexcept
    {
        if (impl != nullptr) {
            return impl->Allocate(size, alignment);
        }
        return MemoryManager::Alloc(size, std::max(alignment, DEFAULT_ALLOC_ALIGNMENT), MemoryTag::Core);
    }

    void SystemAllocator::Deallocate(void *ptr) noexcept
    {
        if (ptr == nullptr) {
            return;
        }
        if (impl != nullptr) {
            impl->Deallocate(ptr);
            return;
        }
        MemoryManager::Free(ptr);
    }

    void *AlignMalloc(size_t size, size_t alignment) noexcept
    {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
            SKY_ASSERT(false && "invalid align malloc");
            return nullptr;
        }
        return MemoryManager::Alloc(size, alignment, MemoryTag::Core);
    }

    void AlignFree(void *ptr) noexcept
    {
        MemoryManager::Free(ptr);
    }

} // namespace sky
