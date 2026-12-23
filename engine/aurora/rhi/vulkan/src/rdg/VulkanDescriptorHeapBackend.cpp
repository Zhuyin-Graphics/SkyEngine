#include "VulkanBindingBackend.h"

#include "VulkanDescriptorHeapLayout.h"
#include <VulkanBuffer.h>
#include <VulkanDevice.h>
#include <VulkanImage.h>
#include <VulkanSampler.h>
#include <VulkanShader.h>
#include <aurora/rdg/FrameBindingLookup.h>
#include <rdg/VulkanDeviceFrameContext.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace sky::aurora {
    namespace {
        class VulkanDescriptorHeapBackend final : public IVulkanBindingBackend {
        public:
            explicit VulkanDescriptorHeapBackend(VulkanDevice &device) : device(device)
            {
            }

            bool UsesDescriptorHeap() const noexcept override
            {
                return true;
            }

            void BeginCommandBuffer(const VulkanDeviceFunctions    &fn,
                                    VkCommandBuffer                 command,
                                    const VulkanFrameHeapBindState &heaps) const noexcept override
            {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (!heaps.enabled) {
                    return;
                }
                if (fn.vkCmdBindResourceHeapEXT && heaps.resourceHeap.heapRange.address != 0) {
                    fn.vkCmdBindResourceHeapEXT(command, &heaps.resourceHeap);
                }
                if (fn.vkCmdBindSamplerHeapEXT && heaps.samplerHeap.heapRange.address != 0) {
                    fn.vkCmdBindSamplerHeapEXT(command, &heaps.samplerHeap);
                }
#else
                (void)fn;
                (void)command;
                (void)heaps;
#endif
            }

            std::variant<FrameError, VulkanFrameBindings>
            ResolveBindings(VulkanDeviceFrameContext                   &context,
                            const DeviceFrameLease                     &lease,
                            VulkanGraphResources                       &resources,
                            VulkanShader                               &shader,
                            const FrameBindingGroups                   &groups,
                            std::optional<uint32_t>                     readOnlyDepthPhysical,
                            const VulkanInputAttachmentContext         *inputCtx,
                            VulkanGraphResources::DescriptorWriteBatch *writeBatch) const override
            {
                (void)inputCtx;
                (void)writeBatch;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                const auto &metrics = device.GetDescriptorHeapMetrics();
                if (!device.IsDescriptorHeapEnabled() || !metrics.IsValid()) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, "Vulkan VK_EXT_descriptor_heap is not enabled on this device"};
                }
                VulkanShaderHeapMappingPlan mappingPlan;
                std::string                 mappingError;
                if (!BuildVulkanDescriptorHeapMappingPlan(shader.GetBindingPlan(), metrics, mappingPlan, mappingError)) {
                    return FrameError{FrameErrorCode::UNSUPPORTED, std::move(mappingError)};
                }

                VulkanFrameBindings result;
                result.hasHeapPush = true;

                const uint32_t                           depthOverride = readOnlyDepthPhysical.value_or(UINT32_MAX);
                std::vector<VkImageViewCreateInfo>       viewCIs;
                std::vector<VkImageDescriptorInfoEXT>    imgDescs;
                std::vector<VkDeviceAddressRangeEXT>     addrRanges;
                std::vector<VkResourceDescriptorInfoEXT> resInfos;
                std::vector<VkHostAddressRangeEXT>       resDsts;
                std::vector<VkSamplerCreateInfo>         smpInfos;
                std::vector<VkHostAddressRangeEXT>       smpDsts;

                uint32_t totalMaxResources = 0u;
                uint32_t totalMaxSamplers  = 0u;
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    totalMaxResources += mappingPlan.setCounts[set].resources;
                    totalMaxSamplers += mappingPlan.setCounts[set].samplers;
                }
                if (totalMaxResources == 0u && totalMaxSamplers == 0u) {
                    return result;
                }
                viewCIs.reserve(totalMaxResources);
                imgDescs.reserve(totalMaxResources);
                addrRanges.reserve(totalMaxResources);
                resInfos.reserve(totalMaxResources);
                resDsts.reserve(totalMaxResources);
                smpInfos.reserve(totalMaxSamplers);
                smpDsts.reserve(totalMaxSamplers);

                // Deduplicate identical physical-set binding groups per compiled frame, matching DescriptorSet caching.
                std::array<bool, MAX_SHADER_SETS>                                            setNeedsWrite{};
                std::array<VulkanGraphResources::HeapSetCacheKey, MAX_SHADER_SETS>           setCacheKeys{};
                std::array<uint8_t *, MAX_SHADER_SETS>                                       setResMapped{};
                std::array<uint8_t *, MAX_SHADER_SETS>                                       setSmpMapped{};

                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    const uint32_t resCount = mappingPlan.setCounts[set].resources;
                    const uint32_t smpCount = mappingPlan.setCounts[set].samplers;
                    if (resCount == 0u && smpCount == 0u) {
                        continue;
                    }
                    const auto setIt = shader.GetBindingPlan().sets.find(set);
                    if (setIt == shader.GetBindingPlan().sets.end()) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing physical set plan for Vulkan descriptor heap"};
                    }
                    const uint32_t logicalSet = setIt->second.logicalSet;
                    if (logicalSet >= groups.size() || !groups[logicalSet].group) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical binding group for Vulkan descriptor heap"};
                    }
                    const auto &use       = groups[logicalSet];
                    const auto &groupData = use.group->GetData();

                    uint32_t setDepthOverride = UINT32_MAX;
                    if (depthOverride != UINT32_MAX) {
                        for (const auto &img : groupData.images) {
                            if (resources.bindings.imageBacking[img.image.index] == depthOverride) {
                                setDepthOverride = depthOverride;
                                break;
                            }
                        }
                    }

                    VulkanGraphResources::HeapSetCacheKey key;
                    key.group         = use.group.get();
                    key.shader        = &shader;
                    key.physicalSet   = set;
                    key.depthOverride = setDepthOverride;
                    for (const auto &slot : mappingPlan.slots) {
                        if (slot.physicalSet != set) {
                            continue;
                        }
                        if (slot.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC ||
                            slot.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                            const auto dyn =
                                std::ranges::find_if(use.bufferUses, [&](const auto &v) { return v.binding == slot.logicalBinding; });
                            key.dynamicOffsets.push_back(dyn == use.bufferUses.end() ? 0u : dyn->dynamicOffset);
                        }
                    }

                    if (const auto cached = resources.heapSetCache.find(key); cached != resources.heapSetCache.end()) {
                        result.heapPush.resourceBase[set] = cached->second.resourceBase;
                        result.heapPush.samplerBase[set]  = cached->second.samplerBase;
                        continue;
                    }

                    auto sliceRes = context.AllocateDescriptorHeapSlice(lease, resCount, smpCount);
                    if (const auto *err = std::get_if<FrameError>(&sliceRes)) {
                        return *err;
                    }
                    const auto slice                  = std::get<VulkanDescriptorHeapSlice>(sliceRes);
                    result.heapPush.resourceBase[set] = slice.resourceBase;
                    result.heapPush.samplerBase[set]  = slice.samplerBase;
                    setNeedsWrite[set]                = true;
                    setCacheKeys[set]                 = std::move(key);
                    setResMapped[set]                 = slice.resourceMapped;
                    setSmpMapped[set]                 = slice.samplerMapped;
                }

                for (const auto &slot : mappingPlan.slots) {
                    if (!setNeedsWrite[slot.physicalSet]) {
                        continue;
                    }
                    if (slot.count != 1u) {
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Graph descriptor arrays are not supported"};
                    }
                    if (slot.logicalSet >= groups.size() || !groups[slot.logicalSet].group) {
                        return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical binding group for Vulkan descriptor heap"};
                    }
                    const auto &use       = groups[slot.logicalSet];
                    const auto &groupData = use.group->GetData();

                    if (slot.isSampler) {
                        const auto found = std::ranges::find_if(groupData.samplers, [&](const auto &v) { return v.binding == slot.logicalBinding; });
                        if (found == groupData.samplers.end() || !found->sampler || found->sampler->GetDevice() != &device) {
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing or foreign logical sampler"};
                        }
                        const auto    *vkSmp = static_cast<const VulkanSampler *>(found->sampler.Get());
                        const uint32_t index = result.heapPush.samplerBase[slot.physicalSet] + slot.localSlot;
                        smpInfos.push_back(vkSmp->GetNativeCreateInfo());
                        smpDsts.push_back({setSmpMapped[slot.physicalSet] + uint64_t(index) * metrics.samplerStride,
                                           static_cast<size_t>(metrics.samplerDescriptorSize)});
                        continue;
                    }

                    const bool uniform =
                        slot.type == ShaderResourceType::UNIFORM_BUFFER || slot.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC;
                    const bool storage =
                        slot.type == ShaderResourceType::STORAGE_BUFFER || slot.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC;
                    const uint32_t index = result.heapPush.resourceBase[slot.physicalSet] + slot.localSlot;

                    if (uniform || storage) {
                        const auto found = std::ranges::find_if(groupData.buffers, [&](const auto &v) { return v.binding == slot.logicalBinding; });
                        if (found == groupData.buffers.end()) {
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical buffer binding"};
                        }
                        uint32_t dynOffset = 0u;
                        if (slot.type == ShaderResourceType::UNIFORM_BUFFER_DYNAMIC || slot.type == ShaderResourceType::STORAGE_BUFFER_DYNAMIC) {
                            const auto dyn =
                                std::ranges::find_if(use.bufferUses, [&](const auto &v) { return v.binding == slot.logicalBinding; });
                            dynOffset = dyn == use.bufferUses.end() ? 0u : dyn->dynamicOffset;
                        }
                        const auto *vkBuf     = resources.buffers[found->range.buffer.index];
                        const auto  alignment = std::max<VkDeviceSize>(1, uniform ? device.GetLimits().minUniformBufferOffsetAlignment
                                                                                  : device.GetLimits().minStorageBufferOffsetAlignment);
                        const auto  maximum   = uniform ? device.GetLimits().maxUniformBufferRange : device.GetLimits().maxStorageBufferRange;
                        const uint64_t finalOffset = found->range.offset + dynOffset;
                        if (!vkBuf->GetDescriptor().usage.TestBit(uniform ? BufferUsageFlagBit::UNIFORM : BufferUsageFlagBit::STORAGE) ||
                            (finalOffset % alignment) != 0u || found->range.size > maximum || finalOffset > vkBuf->GetSize() ||
                            found->range.size > vkBuf->GetSize() - finalOffset) {
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Invalid Vulkan descriptor heap buffer binding"};
                        }
                        const VkDeviceAddress addr = vkBuf->GetDeviceAddress();
                        if (addr == 0) {
                            return FrameError{FrameErrorCode::INVALID_STATE, "Vulkan buffer lacks VkDeviceAddress for descriptor heap"};
                        }
                        addrRanges.push_back({addr + finalOffset, found->range.size});
                        VkResourceDescriptorInfoEXT info{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
                        info.type               = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                        info.data.pAddressRange = &addrRanges.back();
                        resInfos.push_back(info);
                        resDsts.push_back({setResMapped[slot.physicalSet] + uint64_t(index) * metrics.resourceStride,
                                           static_cast<size_t>(metrics.bufferDescriptorSize)});
                    } else if (slot.type == ShaderResourceType::SAMPLED_IMAGE || slot.type == ShaderResourceType::STORAGE_IMAGE) {
                        const auto found = std::ranges::find_if(groupData.images, [&](const auto &v) { return v.binding == slot.logicalBinding; });
                        if (found == groupData.images.end()) {
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Missing logical image binding"};
                        }
                        const bool storageImage = slot.type == ShaderResourceType::STORAGE_IMAGE;
                        auto       normalized   = resources.ResolveDeclaredView({slot.logicalSet, found->binding, found->image, found->view}, storageImage);
                        if (const auto *err = std::get_if<FrameError>(&normalized)) {
                            return *err;
                        }
                        const auto  &range   = std::get<RasterImageView>(normalized);
                        const auto  *vkImage = resources.images[found->image.index];
                        const VulkanImageViewKey viewKey{range.type == ImageViewType::VIEW_2D_ARRAY ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                                                         VkImageAspectFlags(vkImage->GetDescriptor().format == PixelFormat::D32
                                                                                ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                                : VK_IMAGE_ASPECT_COLOR_BIT),
                                                         range.baseMip, range.mipCount, range.baseLayer, range.layerCount};
                        // Descriptor heap writes image descriptors directly from VkImageViewCreateInfo without creating VkImageView objects.
                        viewCIs.push_back(vkImage->BuildViewCreateInfo(viewKey));
                        const bool          coSampledDepth = depthOverride != UINT32_MAX && resources.bindings.imageBacking[found->image.index] == depthOverride;
                        const VkImageLayout layout         = storageImage   ? VK_IMAGE_LAYOUT_GENERAL
                                                             : coSampledDepth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                                              : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        VkImageDescriptorInfoEXT imgDesc{VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT};
                        imgDesc.pView  = &viewCIs.back();
                        imgDesc.layout = layout;
                        imgDescs.push_back(imgDesc);

                        VkResourceDescriptorInfoEXT info{VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT};
                        info.type        = storageImage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                        info.data.pImage = &imgDescs.back();
                        resInfos.push_back(info);
                        resDsts.push_back({setResMapped[slot.physicalSet] + uint64_t(index) * metrics.resourceStride,
                                           static_cast<size_t>(metrics.imageDescriptorSize)});
                    } else {
                        return FrameError{FrameErrorCode::UNSUPPORTED, "Unsupported Vulkan descriptor heap resource kind"};
                    }
                }

                const auto &fn = device.GetDeviceFn();
                if (!resInfos.empty()) {
                    const VkResult status = fn.vkWriteResourceDescriptorsEXT(device.GetNativeHandle(), static_cast<uint32_t>(resInfos.size()),
                                                                             resInfos.data(), resDsts.data());
                    if (status != VK_SUCCESS) {
                        return VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
                    }
                }
                if (!smpInfos.empty()) {
                    const VkResult status = fn.vkWriteSamplerDescriptorsEXT(device.GetNativeHandle(), static_cast<uint32_t>(smpInfos.size()),
                                                                            smpInfos.data(), smpDsts.data());
                    if (status != VK_SUCCESS) {
                        return VulkanFrameError(status, FrameErrorCode::COMPILE_FAILED);
                    }
                }
                for (uint32_t set = 0; set < MAX_SHADER_SETS; ++set) {
                    if (setNeedsWrite[set]) {
                        resources.heapSetCache.emplace(
                            std::move(setCacheKeys[set]),
                            VulkanGraphResources::HeapSetCacheEntry{result.heapPush.resourceBase[set], result.heapPush.samplerBase[set]});
                    }
                }
                return result;
#else
                (void)context;
                (void)lease;
                (void)resources;
                (void)shader;
                (void)groups;
                (void)readOnlyDepthPhysical;
                return FrameError{FrameErrorCode::UNSUPPORTED, "VK_EXT_descriptor_heap unavailable at compile time"};
#endif
            }

            void FlushWrites(VulkanDevice &, VulkanGraphResources::DescriptorWriteBatch &) const noexcept override
            {
                // Descriptor heap writes complete directly into host-coherent mapped heap memory in ResolveBindings.
            }

            void BindGraphics(const VulkanDeviceFunctions &fn,
                              VkCommandBuffer              command,
                              VulkanGraphicsBindState     &state,
                              const VulkanDraw            &draw) const noexcept override
            {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (!fn.vkCmdPushDataEXT) {
                    return;
                }
                if (draw.pushConstantSize > 0u) {
                    VkPushDataInfoEXT userPush{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
                    userPush.offset       = kVulkanHeapUserPushOffset;
                    userPush.data.address = draw.pushConstants.data.data();
                    userPush.data.size    = draw.pushConstantSize;
                    fn.vkCmdPushDataEXT(command, &userPush);
                }
                if (draw.hasHeapPush && (!state.hasHeapPush || !(state.heapPush == draw.heapPush))) {
                    VkPushDataInfoEXT setPush{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
                    setPush.offset       = kVulkanHeapSetBasePushOffset;
                    setPush.data.address = &draw.heapPush;
                    setPush.data.size    = sizeof(VulkanHeapPushHeader);
                    fn.vkCmdPushDataEXT(command, &setPush);
                    state.heapPush    = draw.heapPush;
                    state.hasHeapPush = true;
                }
#else
                (void)fn;
                (void)command;
                (void)state;
                (void)draw;
#endif
            }

            void BindCompute(const VulkanDeviceFunctions &fn, VkCommandBuffer command, const VulkanComputeStep &step) const noexcept override
            {
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (!fn.vkCmdPushDataEXT) {
                    return;
                }
                if (step.pushConstantSize > 0u) {
                    VkPushDataInfoEXT userPush{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
                    userPush.offset       = kVulkanHeapUserPushOffset;
                    userPush.data.address = step.pushConstants.data.data();
                    userPush.data.size    = step.pushConstantSize;
                    fn.vkCmdPushDataEXT(command, &userPush);
                }
                if (step.hasHeapPush) {
                    VkPushDataInfoEXT setPush{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
                    setPush.offset       = kVulkanHeapSetBasePushOffset;
                    setPush.data.address = &step.heapPush;
                    setPush.data.size    = sizeof(VulkanHeapPushHeader);
                    fn.vkCmdPushDataEXT(command, &setPush);
                }
#else
                (void)fn;
                (void)command;
                (void)step;
#endif
            }

        private:
            VulkanDevice &device;
        };
    } // namespace

    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorHeapBackend(VulkanDevice &device)
    {
        return std::make_shared<VulkanDescriptorHeapBackend>(device);
    }
} // namespace sky::aurora
