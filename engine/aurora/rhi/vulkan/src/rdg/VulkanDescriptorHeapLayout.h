#pragma once

#include "VulkanDeviceCapabilities.h"
#include <VulkanBindingPlan.h>
#include <aurora/rhi/Core.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sky::aurora {

    // Deterministic 256B vkCmdPushDataEXT partition:
    //   [0..127]   User FramePushConstants (identical across Vulkan/DX12/Metal)
    //   [128..159] Per-set resource/sampler heap base indices (4 sets x 2 heaps x 4B = 32B)
    //   [160..255] Reserved backend headroom (96B)
    inline constexpr uint32_t kVulkanHeapUserPushOffset    = 0u;
    inline constexpr uint32_t kVulkanHeapUserPushMaxSize   = 128u;
    inline constexpr uint32_t kVulkanHeapSetBasePushOffset = 128u;

    struct VulkanHeapPushHeader {
        std::array<uint32_t, MAX_SHADER_SETS> resourceBase{};
        std::array<uint32_t, MAX_SHADER_SETS> samplerBase{};

        bool operator==(const VulkanHeapPushHeader &) const noexcept = default;
    };
    static_assert(sizeof(VulkanHeapPushHeader) == MAX_SHADER_SETS * 2u * sizeof(uint32_t));
    static_assert(kVulkanHeapSetBasePushOffset + sizeof(VulkanHeapPushHeader) <= kVulkanDescriptorHeapMinPushDataSize);

    inline uint64_t AlignUpDescriptorHeap(uint64_t value, uint64_t alignment) noexcept
    {
        if (alignment <= 1u) {
            return value;
        }
        const uint64_t rem = value % alignment;
        if (rem == 0u) {
            return value;
        }
        const uint64_t add = alignment - rem;
        return value > UINT64_MAX - add ? UINT64_MAX : value + add;
    }

    struct VulkanDescriptorHeapMetrics {
        uint64_t resourceStride       = 0;
        uint64_t samplerStride        = 0;
        uint64_t resourceHeapAlign    = 1;
        uint64_t samplerHeapAlign     = 1;
        uint64_t minResourceReserved  = 0;
        uint64_t minSamplerReserved   = 0;
        uint64_t maxResourceHeapSize  = 0;
        uint64_t maxSamplerHeapSize   = 0;
        uint64_t maxPushDataSize      = 0;
        uint64_t imageDescriptorSize   = 0;
        uint64_t bufferDescriptorSize  = 0;
        uint64_t samplerDescriptorSize = 0;

        bool IsValid() const noexcept
        {
            return resourceStride > 0 && samplerStride > 0 && resourceHeapAlign > 0 && samplerHeapAlign > 0 &&
                   maxPushDataSize >= kVulkanDescriptorHeapMinPushDataSize && maxResourceHeapSize > minResourceReserved &&
                   maxSamplerHeapSize > minSamplerReserved;
        }

        static VulkanDescriptorHeapMetrics FromCapabilities(const VulkanDescriptorHeapCapabilities &caps) noexcept
        {
            VulkanDescriptorHeapMetrics m;
            if (!ValidateVulkanDescriptorHeapProperties(caps)) {
                return m;
            }
            const uint64_t resAlign = std::max<uint64_t>(caps.imageDescriptorAlignment, caps.bufferDescriptorAlignment);
            const uint64_t resSize  = std::max<uint64_t>(caps.imageDescriptorSize, caps.bufferDescriptorSize);
            m.resourceStride        = AlignUpDescriptorHeap(resSize, resAlign);
            m.samplerStride         = AlignUpDescriptorHeap(caps.samplerDescriptorSize, caps.samplerDescriptorAlignment);
            m.resourceHeapAlign     = caps.resourceHeapAlignment;
            m.samplerHeapAlign      = caps.samplerHeapAlignment;
            m.minResourceReserved   = caps.minResourceHeapReservedRange;
            m.minSamplerReserved    = caps.minSamplerHeapReservedRange;
            m.maxResourceHeapSize   = caps.maxResourceHeapSize;
            m.maxSamplerHeapSize    = caps.maxSamplerHeapSize;
            m.maxPushDataSize       = caps.maxPushDataSize;
            m.imageDescriptorSize   = caps.imageDescriptorSize;
            m.bufferDescriptorSize  = caps.bufferDescriptorSize;
            m.samplerDescriptorSize = caps.samplerDescriptorSize;
            return m;
        }
    };

    struct VulkanHeapBufferLayout {
        uint64_t descriptorStride = 0;
        uint32_t capacity         = 0;
        uint64_t usableBytes      = 0;
        uint64_t reservedOffset   = 0;
        uint64_t reservedSize     = 0;
        uint64_t totalBytes       = 0;
    };

    inline bool ComputeVulkanHeapBufferLayout(const VulkanDescriptorHeapMetrics &metrics,
                                              uint32_t                           descriptorCapacity,
                                              bool                               isSamplerHeap,
                                              VulkanHeapBufferLayout            &out) noexcept
    {
        out = {};
        if (!metrics.IsValid() || descriptorCapacity == 0u) {
            return false;
        }
        const uint64_t stride      = isSamplerHeap ? metrics.samplerStride : metrics.resourceStride;
        const uint64_t heapAlign   = isSamplerHeap ? metrics.samplerHeapAlign : metrics.resourceHeapAlign;
        const uint64_t minReserved = isSamplerHeap ? metrics.minSamplerReserved : metrics.minResourceReserved;
        const uint64_t maxHeapSize = isSamplerHeap ? metrics.maxSamplerHeapSize : metrics.maxResourceHeapSize;

        if (descriptorCapacity > UINT64_MAX / stride) {
            return false;
        }
        const uint64_t rawUsable = uint64_t(descriptorCapacity) * stride;
        const uint64_t usable    = AlignUpDescriptorHeap(rawUsable, heapAlign);
        if (usable == UINT64_MAX || usable > UINT64_MAX - minReserved) {
            return false;
        }
        const uint64_t total = usable + minReserved;
        if (total > maxHeapSize) {
            return false;
        }
        out.descriptorStride = stride;
        out.capacity         = descriptorCapacity;
        out.usableBytes      = usable;
        out.reservedOffset   = minReserved > 0u ? usable : 0u;
        out.reservedSize     = minReserved;
        out.totalBytes       = total;
        return true;
    }

    struct VulkanShaderHeapBindingSlot {
        uint32_t           physicalSet     = 0;
        uint32_t           logicalSet      = 0;
        uint32_t           logicalBinding  = 0;
        uint32_t           physicalBinding = 0;
        uint32_t           count           = 1;
        uint32_t           localSlot       = 0;
        bool               isSampler       = false;
        ShaderResourceType type            = ShaderResourceType::SAMPLER;
    };

    struct VulkanShaderHeapMappingPlan {
        struct SetCounts {
            uint32_t resources = 0;
            uint32_t samplers  = 0;
        };
        std::array<SetCounts, MAX_SHADER_SETS>   setCounts{};
        std::vector<VulkanShaderHeapBindingSlot> slots;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        std::vector<VkDescriptorSetAndBindingMappingEXT> vkMappings;
#endif
    };

    inline bool BuildVulkanDescriptorHeapMappingPlan(const VulkanBindingPlan           &plan,
                                                     const VulkanDescriptorHeapMetrics &metrics,
                                                     VulkanShaderHeapMappingPlan       &out,
                                                     std::string                       &error)
    {
        out = {};
        if (!metrics.IsValid()) {
            error = "Invalid Vulkan descriptor heap metrics";
            return false;
        }
        if (metrics.resourceStride > UINT32_MAX || metrics.samplerStride > UINT32_MAX) {
            error = "Vulkan descriptor heap stride exceeds 32-bit mapping offset range";
            return false;
        }

        for (const auto &[setIndex, setPlan] : plan.sets) {
            if (setIndex >= MAX_SHADER_SETS) {
                error = "Vulkan descriptor heap supports logical/physical sets 0..3 only";
                return false;
            }
            auto &counts = out.setCounts[setIndex];
            for (const auto &binding : setPlan.bindings) {
                if (binding.type == ShaderResourceType::INPUT_ATTACHMENT) {
                    error = "Shader uses INPUT_ATTACHMENT which requires DescriptorSet fallback path";
                    return false;
                }
                const bool isSampler = binding.type == ShaderResourceType::SAMPLER;
                const uint32_t localSlot = isSampler ? counts.samplers : counts.resources;
                if (binding.count == 0u || binding.count > UINT32_MAX - localSlot) {
                    error = "Vulkan descriptor heap slot count overflow";
                    return false;
                }
                const uint64_t stride = isSampler ? metrics.samplerStride : metrics.resourceStride;
                if (uint64_t(localSlot) > UINT32_MAX / stride) {
                    error = "Vulkan descriptor heap local offset overflow";
                    return false;
                }
                if (isSampler) {
                    counts.samplers += binding.count;
                } else {
                    counts.resources += binding.count;
                }

                VulkanShaderHeapBindingSlot slot;
                slot.physicalSet     = setIndex;
                slot.logicalSet      = binding.logicalSet;
                slot.logicalBinding  = binding.logicalBinding;
                slot.physicalBinding = binding.physicalBinding;
                slot.count           = binding.count;
                slot.localSlot       = localSlot;
                slot.isSampler       = isSampler;
                slot.type            = binding.type;
                out.slots.push_back(slot);

#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                VkDescriptorSetAndBindingMappingEXT mapping{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
                mapping.descriptorSet = setIndex;
                mapping.firstBinding  = binding.physicalBinding;
                mapping.bindingCount  = 1u;
                mapping.source        = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;

                if (isSampler) {
                    mapping.resourceMask                         = VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT;
                    mapping.sourceData.pushIndex.heapOffset      = static_cast<uint32_t>(uint64_t(localSlot) * stride);
                    mapping.sourceData.pushIndex.pushOffset      = kVulkanHeapSetBasePushOffset + (MAX_SHADER_SETS + setIndex) * sizeof(uint32_t);
                    mapping.sourceData.pushIndex.heapIndexStride = static_cast<uint32_t>(stride);
                    mapping.sourceData.pushIndex.heapArrayStride = static_cast<uint32_t>(stride);
                } else {
                    switch (binding.type) {
                    case ShaderResourceType::SAMPLED_IMAGE:
                        mapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT;
                        break;
                    case ShaderResourceType::STORAGE_IMAGE:
                        mapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT | VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT;
                        break;
                    case ShaderResourceType::UNIFORM_BUFFER:
                    case ShaderResourceType::UNIFORM_BUFFER_DYNAMIC:
                        mapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT;
                        break;
                    case ShaderResourceType::STORAGE_BUFFER:
                    case ShaderResourceType::STORAGE_BUFFER_DYNAMIC:
                        mapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT |
                                               VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT;
                        break;
                    default:
                        error = "Unsupported shader resource type for Vulkan descriptor heap mapping";
                        return false;
                    }
                    mapping.sourceData.pushIndex.heapOffset      = static_cast<uint32_t>(uint64_t(localSlot) * stride);
                    mapping.sourceData.pushIndex.pushOffset      = kVulkanHeapSetBasePushOffset + setIndex * sizeof(uint32_t);
                    mapping.sourceData.pushIndex.heapIndexStride = static_cast<uint32_t>(stride);
                    mapping.sourceData.pushIndex.heapArrayStride = static_cast<uint32_t>(stride);
                }
                out.vkMappings.push_back(mapping);
#endif
            }
        }
        return true;
    }

} // namespace sky::aurora
