#include "VulkanBindingBackend.h"

#include "VulkanBindlessTable.h"
#include <VulkanDevice.h>

namespace sky::aurora {
    namespace {
        class VulkanDescriptorSetBackend final : public IVulkanBindingBackend {
        public:
            explicit VulkanDescriptorSetBackend(VulkanDevice &device) : device(device)
            {
            }

            std::variant<FrameError, VulkanFrameBindings>
            ResolveBindings(VulkanRenderBackend                        &backend,
                            BackendFrameSlot                            slot,
                            VulkanGraphResources                       &resources,
                            VulkanShader                               &shader,
                            const FrameBindingGroups                   &groups,
                            std::optional<uint32_t>                     readOnlyDepthPhysical,
                            const VulkanInputAttachmentContext         *inputCtx,
                            VulkanGraphResources::DescriptorWriteBatch *writeBatch) const override
            {
                return resources.ResolveBindings(backend, slot, shader, groups, readOnlyDepthPhysical, inputCtx, writeBatch);
            }

            void FlushWrites(VulkanDevice &dev, VulkanGraphResources::DescriptorWriteBatch &batch) const noexcept override
            {
                batch.Flush(dev);
            }

            void BindGraphics(const VulkanDeviceFunctions &fn,
                              VkCommandBuffer              command,
                              VulkanGraphicsBindState     &state,
                              const VulkanDraw            &draw) const noexcept override
            {
                if (draw.layout != state.layout) {
                    state.sets             = {};
                    state.boundBindlessSet = false;
                    state.layout           = draw.layout;
                }
                for (const auto &set : draw.sets) {
                    const uint32_t offsetCnt = static_cast<uint32_t>(set.offsets.size());
                    bool           sameSet   = set.set < MAX_SHADER_SETS && state.sets[set.set].descriptor == set.descriptor &&
                                               state.sets[set.set].offsetCnt == offsetCnt;
                    if (sameSet && offsetCnt > 0) {
                        for (uint32_t oi = 0; oi < offsetCnt; ++oi) {
                            if (state.sets[set.set].offsets[oi] != set.offsets[oi]) {
                                sameSet = false;
                                break;
                            }
                        }
                    }
                    if (!sameSet) {
                        fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.layout, set.set, 1, &set.descriptor, offsetCnt,
                                                   set.offsets.data());
                        if (set.set < MAX_SHADER_SETS) {
                            state.sets[set.set] = {set.descriptor, set.offsets.data(), offsetCnt};
                        }
                    }
                }
                if (draw.bindBindlessSet && !state.boundBindlessSet) {
                    const auto *bindless = device.GetBindlessTable();
                    if (bindless && bindless->GetIndexingDescriptorSet() != VK_NULL_HANDLE) {
                        const VkDescriptorSet set4 = bindless->GetIndexingDescriptorSet();
                        fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.layout, MAX_SHADER_SETS, 1, &set4, 0, nullptr);
                        state.boundBindlessSet = true;
                    }
                }
                if (draw.pushConstantSize > 0 && draw.pushConstantStages != 0) {
                    fn.vkCmdPushConstants(command, draw.layout, draw.pushConstantStages, 0u, draw.pushConstantSize, draw.pushConstants.data.data());
                }
            }

            void BindCompute(const VulkanDeviceFunctions &fn, VkCommandBuffer command, const VulkanComputeStep &step) const noexcept override
            {
                for (const auto &set : step.sets) {
                    fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, step.layout, set.set, 1, &set.descriptor,
                                               static_cast<uint32_t>(set.offsets.size()), set.offsets.data());
                }
                if (step.bindBindlessSet) {
                    const auto *bindless = device.GetBindlessTable();
                    if (bindless && bindless->GetIndexingDescriptorSet() != VK_NULL_HANDLE) {
                        const VkDescriptorSet set4 = bindless->GetIndexingDescriptorSet();
                        fn.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, step.layout, MAX_SHADER_SETS, 1, &set4, 0, nullptr);
                    }
                }
                if (step.pushConstantSize > 0 && step.pushConstantStages != 0) {
                    fn.vkCmdPushConstants(command, step.layout, step.pushConstantStages, 0u, step.pushConstantSize, step.pushConstants.data.data());
                }
            }

        private:
            VulkanDevice &device;
        };
    } // namespace

    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorSetBackend(VulkanDevice &device)
    {
        return std::make_shared<VulkanDescriptorSetBackend>(device);
    }
} // namespace sky::aurora
