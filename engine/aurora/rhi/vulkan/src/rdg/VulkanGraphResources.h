#pragma once

#include "VulkanDescriptorHeapLayout.h"
#include "VulkanFrameCompiler.h"
#include <VulkanBuffer.h>
#include <VulkanImage.h>
#include <VulkanPipelineState.h>
#include <algorithm>
#include <aurora/rdg/FrameBindings.h>
#include <common/FrameEncodingDispatcher.h>
#include <common/RenderPassPlanner.h>
#include <map>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace sky::aurora {
    class VulkanShader;
    class IVulkanBindingBackend;
    struct VulkanResourceAccess {
        VkPipelineStageFlags2 stage  = 0;
        VkAccessFlags2        access = 0;
    };
    struct VulkanBarriers {
        std::vector<VkMemoryBarrier2>       memory;
        std::vector<VkBufferMemoryBarrier2> buffers;
        std::vector<VkImageMemoryBarrier2>  images;
        uint32_t                            Count() const noexcept
        {
            return static_cast<uint32_t>(memory.size() + buffers.size() + images.size());
        }
        void                                Encode(const VulkanDeviceFunctions &, VkCommandBuffer) const noexcept;
    };
    struct VulkanTransferStep {
        VulkanBarriers    before;
        VkBuffer          source      = VK_NULL_HANDLE;
        VkBuffer          destination = VK_NULL_HANDLE;
        VkImage           image       = VK_NULL_HANDLE;
        VkBufferCopy      bufferRegion{};
        VkBufferImageCopy imageRegion{};
        uint32_t          profilePass = UINT32_MAX;
        void              Encode(const VulkanDeviceFunctions &, VkCommandBuffer, VkQueryPool = VK_NULL_HANDLE, uint32_t querySlot = UINT32_MAX) const noexcept;
    };
    struct VulkanDescriptorSet {
        uint32_t              set        = 0;
        VkDescriptorSet       descriptor = VK_NULL_HANDLE;
        std::vector<uint32_t> offsets;
    };
    struct VulkanFrameBindings {
        std::vector<VulkanDescriptorSet> sets;
        VulkanHeapPushHeader             heapPush{};
        bool                             hasHeapPush = false;
    };
    struct VulkanDraw {
        CounterPtr<VulkanGraphicsPipeline> pipeline;
        CmdDrawLinear                      command;
        VkRect2D                           scissor{};
        std::vector<VkBuffer>              vertices;
        std::vector<VkDeviceSize>          vertexOffsets;
        VkBuffer                           index       = VK_NULL_HANDLE;
        VkDeviceSize                       indexOffset = 0;
        VkIndexType                        indexType   = VK_INDEX_TYPE_UINT32;
        CmdDrawIndexed                     indexed;
        VkBuffer                           indirect          = VK_NULL_HANDLE;
        VkDeviceSize                       indirectOffset    = 0;
        uint32_t                           indirectDrawCount = 0;
        uint32_t                           indirectStride    = 0;
        VkPipelineLayout                   layout             = VK_NULL_HANDLE;
        bool                               bindBindlessSet    = false;
        std::vector<VulkanDescriptorSet>   sets;
        VulkanHeapPushHeader               heapPush{};
        bool                               hasHeapPush        = false;
        FramePushConstants                 pushConstants;
        VkShaderStageFlags                 pushConstantStages = 0;
        uint32_t                           pushConstantSize   = 0;
    };
    struct VulkanComputeStep {
        VulkanBarriers                    before;
        CounterPtr<VulkanComputePipeline> pipeline;
        VkPipelineLayout                  layout          = VK_NULL_HANDLE;
        bool                              bindBindlessSet = false;
        std::vector<VulkanDescriptorSet>  sets;
        VulkanHeapPushHeader              heapPush{};
        bool                              hasHeapPush = false;
        FramePushConstants                pushConstants;
        VkShaderStageFlags                pushConstantStages = 0;
        uint32_t                          pushConstantSize   = 0;
        uint32_t                          groupsX = 1, groupsY = 1, groupsZ = 1;
        VkBuffer                          indirect       = VK_NULL_HANDLE;
        VkDeviceSize                      indirectOffset = 0;
        uint32_t                          profilePass    = UINT32_MAX;
        void                              Encode(const VulkanDeviceFunctions &,
                                                 VkCommandBuffer,
                                                 const IVulkanBindingBackend &,
                                                 VkQueryPool = VK_NULL_HANDLE,
                                                 uint32_t querySlot = UINT32_MAX) const noexcept;
    };
    struct VulkanCustomStep {
        VulkanBarriers                                before;
        std::shared_ptr<const FrameCustomPassEncoder> encoder;
        std::vector<Image *>                          images;
        std::vector<Buffer *>                         buffers;
        uint32_t                                      profilePass = UINT32_MAX;
        FrameOperationResult Encode(const VulkanDeviceFunctions &, VkCommandBuffer, CommandBuffer &, VkQueryPool = VK_NULL_HANDLE, uint32_t querySlot = UINT32_MAX) const noexcept;
    };
    struct VulkanInputAttachmentContext {
        bool                                        dynamicLocalRead   = false;
        bool                                        depthUsesLocalRead = false;
        std::array<uint32_t, MAX_COLOR_ATTACHMENTS> generalPhysicalImages{};
        uint32_t                                    generalCount = 0;

        bool HasGeneral(uint32_t physical) const noexcept
        {
            for (uint32_t i = 0; i < generalCount; ++i)
                if (generalPhysicalImages[i] == physical)
                    return true;
            return false;
        }
    };
    struct VulkanDynamicDrawScope {
        AttachmentFormat           unionFormat;
        VulkanDynamicLocalReadInfo localRead;
        uint64_t                   scopeIdentity = 0;
    };
    class VulkanGraphResources;
    void EncodeVulkanDraws(const VulkanDeviceFunctions &,
                           VkCommandBuffer,
                           const IVulkanBindingBackend &,
                           VkExtent2D,
                           std::span<const VulkanDraw>) noexcept;
    std::variant<FrameError, std::vector<VulkanDraw>> ResolveVulkanDraws(VulkanDevice                       &device,
                                                                         VulkanRenderBackend                &backend,
                                                                         BackendFrameSlot                    slot,
                                                                         VulkanGraphResources               &resources,
                                                                         const IVulkanBindingBackend        &bindingBackend,
                                                                         const FrameRasterPass              &pass,
                                                                         const ResolvedRasterColors         &colors,
                                                                         VkExtent2D                          extent,
                                                                         const SubpassInfo                  *subpass,
                                                                         const VulkanDynamicDrawScope       *dynamicScope = nullptr,
                                                                         const VulkanInputAttachmentContext *inputCtx     = nullptr);
    std::variant<FrameError, VulkanComputeStep>       ResolveVulkanCompute(VulkanDevice &,
                                                                           VulkanRenderBackend &,
                                                                           BackendFrameSlot,
                                                                           VulkanGraphResources &,
                                                                           const IVulkanBindingBackend &,
                                                                           const FrameComputePass &,
                                                                           const FramePassResourceUses &);
    FrameError                                        VulkanFrameError(VkResult, FrameErrorCode) noexcept;

    // Allocation helpers and access tracking; each compiler decides scopes, transitions and command order.
    class VulkanGraphResources {
    public:
        VulkanGraphResources(VulkanDevice                    &device,
                             const FrameGraphData            &data,
                             const ResolvedFrameGraphHandles &resolved,
                             uint64_t                         epoch)
            : epoch(epoch), device(device), data(data), resolvedHandles(resolved)
        {
        }
        Shader *FindShader(ShaderHandle handle) const noexcept
        {
            return resolvedHandles.FindShader(handle);
        }
        Sampler *FindSampler(SamplerHandle handle) const noexcept
        {
            return resolvedHandles.FindSampler(handle);
        }
        std::optional<FrameError>                    Resolve(const FrameGraphAnalysis &, const FrameTransientAcquireHints *hints = nullptr);
        std::variant<FrameError, VulkanTransferStep> Copy(const BufferCopyPass &, const FramePassResourceUses &);
        std::variant<FrameError, VulkanTransferStep> Copy(const BufferImageCopyPass &, const FramePassResourceUses &);
        std::variant<FrameError, VulkanCustomStep>   Custom(const FrameCustomPass &, const FramePassResourceUses &);
        std::optional<FrameError>                    RasterInputs(const FramePassResourceUses &,
                                                                  VulkanBarriers &,
                                                                  std::optional<uint32_t> readOnlyDepthPhysical = {});
        std::optional<FrameError>                    ShaderInputs(const FramePassResourceUses &, VulkanBarriers &);
        void                                         TransferInputs(const FramePassResourceUses &, VulkanBarriers &);
        struct DescriptorWriteBatch {
            struct Entry {
                VkWriteDescriptorSet write{};
                uint32_t             infoIndex = 0;
                bool                 isBuffer  = false;
            };
            std::vector<Entry>                  entries;
            std::vector<VkDescriptorBufferInfo> bufferInfos;
            std::vector<VkDescriptorImageInfo>  imageInfos;
            std::vector<VkWriteDescriptorSet>   writes;

            void Flush(VulkanDevice &device) noexcept;
        };
        std::variant<FrameError, VulkanFrameBindings>
        ResolveBindings(VulkanRenderBackend &,
                        BackendFrameSlot,
                        VulkanShader &,
                        const FrameBindingGroups &,
                        std::optional<uint32_t>             readOnlyDepthPhysical = {},
                        const VulkanInputAttachmentContext *inputCtx              = nullptr,
                        DescriptorWriteBatch               *writeBatch            = nullptr);
        std::variant<FrameError, RasterImageView> ResolveDeclaredView(const FrameImageBinding &, bool storage = false) const;
        // Views are cached inside VulkanImage and kept alive by FrameResourceBindings through GPU retirement.
        std::variant<FrameError, VkImageView> ImageView(uint32_t, const RasterImageView &, VulkanImageViewKey *outKey = nullptr);
        std::variant<FrameError, VkImageView> AttachmentView(GraphImageHandle, const RasterAttachmentView &, VulkanImageViewKey *outKey = nullptr);
        void        ImageBarrier(uint32_t, VkImageLayout target, VulkanBarriers &, const ImageSubRange &range = {});
        void        ImageBarrier(uint32_t, ImageLayout target, VulkanBarriers &, const ImageSubRange &range = {});
        void        BufferBarrier(uint32_t, CopyBufferState target, VulkanBarriers &, VkPipelineStageFlags2 stages = 0, VkAccessFlags2 access = 0);
        VulkanResourceAccess ActivateAliasedBuffer(uint32_t index, VulkanBarriers &out);
        VulkanResourceAccess ActivateAliasedImage(uint32_t index, VulkanBarriers &out);
        void        Finish(const FrameGraphAnalysis &, VulkanBarriers &);
        VkImageLayout GetImageState(uint32_t index, uint32_t subresource) const
        {
            return imageStates[bindings.imageBacking[index]][subresource];
        }
        void SetImageState(uint32_t index, uint32_t subresource, VkImageLayout state)
        {
            imageStates[bindings.imageBacking[index]][subresource] = state;
        }
        void SetImageState(uint32_t index, uint32_t subresource, ImageLayout state);
        FrameResourceBindings       bindings;
        std::vector<VulkanBuffer *> buffers;
        std::vector<VulkanImage *>  images;

        struct HeapSetCacheKey {
            const FrameBindingGroup *group         = nullptr;
            const VulkanShader      *shader        = nullptr;
            uint32_t                 physicalSet   = 0;
            uint32_t                 depthOverride = UINT32_MAX;
            std::vector<uint32_t>    dynamicOffsets;
        };
        struct HeapSetCacheHash {
            size_t operator()(const HeapSetCacheKey &k) const noexcept
            {
                uint64_t h = k.group ? k.group->GetHash() : 0ull;
                h ^= reinterpret_cast<uintptr_t>(k.shader) * 0x9e3779b97f4a7c15ull;
                h ^= (static_cast<uint64_t>(k.physicalSet) << 32) | k.depthOverride;
                for (uint32_t off : k.dynamicOffsets) {
                    h ^= static_cast<uint64_t>(off) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                }
                return static_cast<size_t>(h);
            }
        };
        struct HeapSetCacheEqual {
            bool operator()(const HeapSetCacheKey &a, const HeapSetCacheKey &b) const noexcept
            {
                return a.shader == b.shader && a.physicalSet == b.physicalSet && a.depthOverride == b.depthOverride &&
                       a.dynamicOffsets == b.dynamicOffsets && FrameBindingGroupEqual{}(a.group, b.group);
            }
        };
        struct HeapSetCacheEntry {
            uint32_t resourceBase = 0;
            uint32_t samplerBase  = 0;
        };
        std::unordered_map<HeapSetCacheKey, HeapSetCacheEntry, HeapSetCacheHash, HeapSetCacheEqual> heapSetCache;

    private:
        uint64_t                         epoch;
        VulkanDevice                    &device;
        const FrameGraphData            &data;
        const ResolvedFrameGraphHandles &resolvedHandles;
        std::vector<VulkanResourceAccess>       bufferStates;
        std::vector<std::vector<VkImageLayout>> imageStates;
        struct AliasPred {
            bool     isImage  = false;
            uint32_t physical = 0;
        };
        std::vector<std::vector<AliasPred>> aliasBufferPreds, aliasImagePreds;
        std::vector<uint8_t>                aliasBufferActivated, aliasImageActivated;
        VulkanResourceAccess                ActivateAliasedResource(uint32_t                                     physical,
                                                                    std::vector<uint8_t>                        &activated,
                                                                    const std::vector<std::vector<AliasPred>>   &preds,
                                                                    VulkanBarriers                              &out);
        struct BindingGroupKey {
            const FrameBindingGroup *group          = nullptr;
            uint32_t                 depthOverride  = UINT32_MAX;
            uint64_t                 inputLayoutKey = 0;
        };
        struct BindingGroupKeyHash {
            size_t operator()(const BindingGroupKey &k) const noexcept
            {
                uint64_t h = k.group ? k.group->GetHash() : 0ull;
                h ^= static_cast<uint64_t>(k.depthOverride) * 0x9e3779b97f4a7c15ull;
                h ^= k.inputLayoutKey + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
                return static_cast<size_t>(h);
            }
        };
        struct BindingGroupKeyEqual {
            bool operator()(const BindingGroupKey &a, const BindingGroupKey &b) const noexcept
            {
                return a.depthOverride == b.depthOverride && a.inputLayoutKey == b.inputLayoutKey &&
                       FrameBindingGroupEqual{}(a.group, b.group);
            }
        };
        std::unordered_map<BindingGroupKey, VulkanFrameBindings, BindingGroupKeyHash, BindingGroupKeyEqual> bindingGroups;
    };

    struct VulkanPreparedCompile {
        FrameGraphAnalysis                    semantic;
        RenderPassPlan                        rpPlan;
        std::unique_ptr<VulkanGraphResources> resources;
        std::unique_ptr<VulkanCompiledFrame>  plan;
    };

    std::variant<FrameError, FrameNoWork, VulkanPreparedCompile> PrepareVulkanCompile(VulkanDevice                    &device,
                                                                                      const FrozenFrameGraph          &graph,
                                                                                      BackendFrameSlot                 slot,
                                                                                      const ResolvedFrameGraphHandles &resolved,
                                                                                      bool                             dynamicRendering) noexcept;

    void RebindVulkanDescriptorHeaps(const VulkanDeviceFunctions    &fn,
                                     VkCommandBuffer                 command,
                                     const IVulkanBindingBackend    &bindingBackend,
                                     const VulkanFrameHeapBindState *heapBind) noexcept;

    template <class StepVariant, class ClearStep>
    bool EncodeVulkanCommonStep(const VulkanDeviceFunctions    &fn,
                                VkCommandBuffer                 command,
                                CommandBuffer                  &rhi,
                                const IVulkanBindingBackend    &bindingBackend,
                                const VulkanFrameHeapBindState *heapBind,
                                VkQueryPool                     profilePool,
                                const auto                     &querySlotOf,
                                const StepVariant              &step,
                                std::optional<FrameError>      &encodeError) noexcept
    {
        if (const auto *copy = std::get_if<VulkanTransferStep>(&step)) {
            copy->Encode(fn, command, profilePool, querySlotOf(copy->profilePass));
            return true;
        }
        if (const auto *compute = std::get_if<VulkanComputeStep>(&step)) {
            compute->Encode(fn, command, bindingBackend, profilePool, querySlotOf(compute->profilePass));
            return true;
        }
        if (const auto *custom = std::get_if<VulkanCustomStep>(&step)) {
            if (auto result = custom->Encode(fn, command, rhi, profilePool, querySlotOf(custom->profilePass));
                auto *error = std::get_if<FrameError>(&result)) {
                encodeError = std::move(*error);
            } else {
                // Custom passes may bind legacy descriptor sets, invalidating primary CB descriptor heap bindings.
                RebindVulkanDescriptorHeaps(fn, command, bindingBackend, heapBind);
            }
            return true;
        }
        if (const auto *clear = std::get_if<ClearStep>(&step)) {
            clear->Encode(fn, command, profilePool, querySlotOf(clear->logicalPass));
            return true;
        }
        return false;
    }

    inline std::vector<VulkanFragmentRange> PlanVulkanDrawChunks(VulkanCompiledFrame      &plan,
                                                                 std::span<const uint32_t> rasterDrawCounts,
                                                                 uint32_t                  workerCount,
                                                                 uint32_t                  maxRecordings)
    {
        std::vector<VulkanFragmentRange> ranges(rasterDrawCounts.size());
        if (workerCount <= 1 || maxRecordings <= 1 || rasterDrawCounts.empty())
            return ranges;

        // Offload heavy passes (>= 32 draws) and, when multiple moderate passes accumulate >= 64 draws,
        // distribute those moderate passes (>= 16 draws each) across workers; tiny frames stay inline.
        std::vector<uint32_t> heavyPasses;
        uint64_t              heavyDraws        = 0;
        uint32_t              moderatePassCount = 0;
        uint64_t              moderateDraws     = 0;
        constexpr uint32_t    kModeratePassMin  = kMinDrawsPerParallelChunk / 2;
        for (uint32_t i = 0; i < rasterDrawCounts.size(); ++i) {
            if (rasterDrawCounts[i] >= kModeratePassMin) {
                ++moderatePassCount;
                moderateDraws += rasterDrawCounts[i];
            }
        }
        const bool     useMultiPass = moderatePassCount >= 2 && moderateDraws >= kMinDrawsPerParallelChunk * 2;
        const uint32_t minPassDraws = useMultiPass ? kModeratePassMin : kMinDrawsPerParallelChunk;
        for (uint32_t i = 0; i < rasterDrawCounts.size(); ++i) {
            if (rasterDrawCounts[i] >= minPassDraws) {
                heavyPasses.push_back(i);
                heavyDraws += rasterDrawCounts[i];
            }
        }
        if (heavyPasses.empty())
            return ranges;

        if (heavyPasses.size() > maxRecordings) {
            std::stable_sort(heavyPasses.begin(), heavyPasses.end(),
                             [&](uint32_t a, uint32_t b) { return rasterDrawCounts[a] > rasterDrawCounts[b]; });
            heavyPasses.resize(maxRecordings);
            std::sort(heavyPasses.begin(), heavyPasses.end());
            heavyDraws = 0;
            for (uint32_t idx : heavyPasses)
                heavyDraws += rasterDrawCounts[idx];
        }

        const uint32_t totalBudget =
            std::min<uint32_t>(maxRecordings, std::max<uint32_t>(static_cast<uint32_t>(heavyPasses.size()), workerCount * 4));
        std::vector<uint32_t> passBudgets(heavyPasses.size(), 1u);
        uint32_t              extra = totalBudget - static_cast<uint32_t>(heavyPasses.size());
        for (size_t i = 0; i < heavyPasses.size() && extra > 0; ++i) {
            const uint32_t draws     = rasterDrawCounts[heavyPasses[i]];
            const uint32_t maxUseful = (draws + kMinDrawsPerParallelChunk - 1) / kMinDrawsPerParallelChunk;
            if (maxUseful <= 1)
                continue;
            const uint32_t share = std::max<uint32_t>(1u, static_cast<uint32_t>((uint64_t{extra} * draws + heavyDraws - 1) / heavyDraws));
            const uint32_t grant = std::min<uint32_t>({extra, share, maxUseful - 1});
            passBudgets[i] += grant;
            extra -= grant;
        }
        for (size_t i = 0; i < heavyPasses.size() && extra > 0; ++i) {
            const uint32_t draws     = rasterDrawCounts[heavyPasses[i]];
            const uint32_t maxUseful = (draws + kMinDrawsPerParallelChunk - 1) / kMinDrawsPerParallelChunk;
            if (passBudgets[i] < maxUseful) {
                const uint32_t grant = std::min<uint32_t>(extra, maxUseful - passBudgets[i]);
                passBudgets[i] += grant;
                extra -= grant;
            }
        }

        for (size_t i = 0; i < heavyPasses.size(); ++i) {
            const uint32_t passIndex    = heavyPasses[i];
            const uint32_t drawCount    = rasterDrawCounts[passIndex];
            const uint32_t chunkSize    = AdaptiveDrawChunkSize(drawCount, workerCount, passBudgets[i]);
            const uint32_t boundedChunk = std::max<uint32_t>(chunkSize, (drawCount + passBudgets[i] - 1) / passBudgets[i]);
            VulkanFragmentRange range{static_cast<uint32_t>(plan.encodeTasks.size()), 0};
            for (uint32_t firstDraw = 0; firstDraw < drawCount;) {
                const uint32_t count = std::min<uint32_t>(boundedChunk, drawCount - firstDraw);
                plan.encodeTasks.push_back({passIndex, firstDraw, count});
                firstDraw += count;
                ++range.count;
            }
            ranges[passIndex] = range;
        }

        if (plan.encodeTasks.size() <= 1) {
            plan.encodeTasks.clear();
            ranges.assign(rasterDrawCounts.size(), {});
        }
        return ranges;
    }
} // namespace sky::aurora
