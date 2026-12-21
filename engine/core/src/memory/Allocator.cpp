//
// Created by blues on 2024/4/19.
//

#include <core/memory/Allocator.h>
#include <core/memory/MemoryRuntime.h>
#include <core/platform/Platform.h>

#include <algorithm>

namespace sky {

    SystemAllocator::SystemAllocator() = default;

    void *SystemAllocator::Allocate(size_t size, size_t alignment) noexcept
    {
        if (impl != nullptr) {
            return impl->Allocate(size, alignment);
        }
        return SkyMem_Alloc(size, std::max(alignment, DEFAULT_ALLOC_ALIGNMENT), 0, static_cast<uint8_t>(MemoryTag::Core));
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
        SkyMem_Free(ptr);
    }

    void *AlignMalloc(size_t size, size_t alignment) noexcept
    {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
            SKY_ASSERT(false && "invalid align malloc");
            return nullptr;
        }
        return SkyMem_Alloc(size, alignment, 0, static_cast<uint8_t>(MemoryTag::Core));
    }

    void AlignFree(void *ptr) noexcept
    {
        SkyMem_Free(ptr);
    }

} // namespace sky
