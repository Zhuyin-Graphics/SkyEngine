#include "VulkanBindingBackend.h"

namespace sky::aurora {
    namespace {
        class VulkanDescriptorSetBackend final : public IVulkanBindingBackend {
        public:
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
                return resources.ResolveBindings(context, lease, shader, groups, readOnlyDepthPhysical, inputCtx, writeBatch);
            }

            void FlushWrites(VulkanDevice &device, VulkanGraphResources::DescriptorWriteBatch &batch) const noexcept override
            {
                batch.Flush(device);
            }

            void BindGraphics(const VulkanDeviceFunctions &fn,
                              VkCommandBuffer              command,
                              VulkanGraphicsBindState     &state,
                              const VulkanDraw            &draw) const noexcept override
            {
                if (draw.layout != state.layout) {
                    state.sets   = {};
                    state.layout = draw.layout;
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
                if (step.pushConstantSize > 0 && step.pushConstantStages != 0) {
                    fn.vkCmdPushConstants(command, step.layout, step.pushConstantStages, 0u, step.pushConstantSize, step.pushConstants.data.data());
                }
            }
        };
    } // namespace

    std::shared_ptr<const IVulkanBindingBackend> CreateVulkanDescriptorSetBackend()
    {
        return std::make_shared<VulkanDescriptorSetBackend>();
    }
} // namespace sky::aurora
