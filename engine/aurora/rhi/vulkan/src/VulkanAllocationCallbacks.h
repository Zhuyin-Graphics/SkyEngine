//
// Created on 2026/12/26.
//

#pragma once

#include <core/memory/Memory.h>
#include <vulkan/vulkan.h>

#include <cstddef>

namespace sky::aurora {

    inline VKAPI_ATTR void *VKAPI_CALL VulkanHostAlloc(void * /*pUserData*/,
                                                       size_t                  size,
                                                       size_t                  alignment,
                                                       VkSystemAllocationScope /*allocationScope*/)
    {
        if (alignment == 0u || (alignment & (alignment - 1u)) != 0u) {
            return nullptr;
        }
        return MemoryManager::Alloc(size, alignment, MemoryTag::AuroraRHI);
    }

    inline VKAPI_ATTR void *VKAPI_CALL VulkanHostRealloc(void * /*pUserData*/,
                                                         void                   *pOriginal,
                                                         size_t                  size,
                                                         size_t                  alignment,
                                                         VkSystemAllocationScope /*allocationScope*/)
    {
        if (size == 0u) {
            if (pOriginal != nullptr) {
                MemoryManager::Free(pOriginal);
            }
            return nullptr;
        }
        if (alignment == 0u || (alignment & (alignment - 1u)) != 0u) {
            return nullptr;
        }
        if (pOriginal == nullptr) {
            return MemoryManager::Alloc(size, alignment, MemoryTag::AuroraRHI);
        }
        return MemoryManager::Realloc(pOriginal, size, alignment, MemoryTag::AuroraRHI);
    }

    inline VKAPI_ATTR void VKAPI_CALL VulkanHostFree(void * /*pUserData*/, void *pMemory)
    {
        if (pMemory != nullptr) {
            MemoryManager::Free(pMemory);
        }
    }

    inline const VkAllocationCallbacks *GetVulkanAllocationCallbacks() noexcept
    {
        static const VkAllocationCallbacks kCallbacks = {
            nullptr,
            &VulkanHostAlloc,
            &VulkanHostRealloc,
            &VulkanHostFree,
            nullptr,
            nullptr,
        };
        return &kCallbacks;
    }

} // namespace sky::aurora
