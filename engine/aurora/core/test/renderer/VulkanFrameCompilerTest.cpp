#include "rdg/VulkanFrameCompiler.h"

#include "GpuTestSupport.h"
#include "graph/FrameGraphBuilder.h"
#include "rdg/VulkanFramebufferCache.h"
#include "rdg/VulkanRenderPassCache.h"
#include <VulkanImage.h>
#include <algorithm>
#include <atomic>
#include <aurora/backend/IRenderBackend.h>
#include <aurora/rdg/FrameBindings.h>
#include <condition_variable>
#include <core/async/ThreadPool.h>
#include <future>
#include <map>
#include <set>

namespace {
    enum class TestVulkanMode : uint8_t { DYNAMIC_RENDERING, RENDER_PASS };
    void EvictFrameCaches(VulkanDevice &device)
    {
        device.GetFramePipelineCache().Clear();
        device.GetFrameComputePipelineCache().Clear();
        device.GetFramebufferCache().Clear();
        device.GetRenderPassCache().Clear();
    }
    struct NativeProbe {
        explicit NativeProbe(VulkanDevice &device) : fn(const_cast<VulkanDeviceFunctions &>(device.GetDeviceFn())), saved(fn)
        {
            EvictFrameCaches(device);
            active                       = this;
            fn.vkCmdBeginRendering       = BeginDynamic;
            fn.vkCmdEndRendering         = EndDynamic;
            fn.vkCmdBeginRenderPass2     = BeginRenderPass;
            fn.vkCmdNextSubpass2         = NextSubpass;
            fn.vkCmdEndRenderPass2       = EndRenderPass;
            fn.vkCmdPipelineBarrier2     = Barrier;
            fn.vkCreateRenderPass2       = CreateRenderPass;
            fn.vkCreateGraphicsPipelines = CreatePipelines;
            fn.vkCreateComputePipelines  = CreateComputePipelines;
            fn.vkDestroyPipeline         = DestroyPipeline;
            fn.vkCreateFramebuffer       = CreateFramebuffer;
            fn.vkDestroyFramebuffer      = DestroyFramebuffer;
            fn.vkDestroyRenderPass       = DestroyRenderPass;
            fn.vkDestroySampler          = DestroySampler;
            fn.vkUpdateDescriptorSets    = UpdateDescriptors;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
            if (fn.vkWriteResourceDescriptorsEXT) {
                fn.vkWriteResourceDescriptorsEXT = WriteResourceDescriptors;
            }
#endif
        }
        ~NativeProbe()
        {
            fn     = saved;
            active = nullptr;
        }
        static void VKAPI_PTR BeginDynamic(VkCommandBuffer command, const VkRenderingInfo *info)
        {
            EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
            EXPECT_FALSE(active->insideScope);
            active->insideScope = true;
            ++active->dynamicBegins;
            active->saved.vkCmdBeginRendering(command, info);
        }
        static void VKAPI_PTR BeginRenderPass(VkCommandBuffer command, const VkRenderPassBeginInfo *info, const VkSubpassBeginInfo *subpass)
        {
            EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
            EXPECT_FALSE(active->insideScope);
            active->insideScope = true;
            ++active->renderPassBegins;
            active->saved.vkCmdBeginRenderPass2(command, info, subpass);
        }
        static void VKAPI_PTR EndDynamic(VkCommandBuffer command)
        {
            EXPECT_TRUE(active->insideScope);
            active->insideScope = false;
            active->saved.vkCmdEndRendering(command);
        }
        static void VKAPI_PTR NextSubpass(VkCommandBuffer command, const VkSubpassBeginInfo *begin, const VkSubpassEndInfo *end)
        {
            EXPECT_TRUE(active->insideScope);
            ++active->subpassTransitions;
            active->saved.vkCmdNextSubpass2(command, begin, end);
        }
        static void VKAPI_PTR EndRenderPass(VkCommandBuffer command, const VkSubpassEndInfo *end)
        {
            EXPECT_TRUE(active->insideScope);
            active->insideScope = false;
            active->saved.vkCmdEndRenderPass2(command, end);
        }
        static void VKAPI_PTR Barrier(VkCommandBuffer command, const VkDependencyInfo *info)
        {
            EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
            if (active->insideScope) {
                EXPECT_TRUE(info->dependencyFlags & VK_DEPENDENCY_BY_REGION_BIT);
                EXPECT_EQ(info->bufferMemoryBarrierCount, 0u);
                EXPECT_EQ(info->imageMemoryBarrierCount, 0u);
            }
            for (uint32_t i = 0; i < info->bufferMemoryBarrierCount; ++i) {
                const auto &barrier = info->pBufferMemoryBarriers[i];
                if ((barrier.dstAccessMask & VK_ACCESS_2_SHADER_STORAGE_READ_BIT) &&
                    (barrier.dstAccessMask & VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT)) {
                    ++active->rasterStorageReads;
                    active->rasterStorageSources |= barrier.srcAccessMask;
                    EXPECT_TRUE(barrier.dstStageMask & VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT);
                    EXPECT_TRUE(barrier.dstStageMask & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT);
                    EXPECT_TRUE(barrier.dstStageMask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
                }
            }
            if (active->inspectStorageStages) {
                auto check = [&](VkAccessFlags2 access, VkPipelineStageFlags2 stages, uint32_t &count) {
                    if (!(access & (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)))
                        return;
                    ++count;
                    EXPECT_TRUE(stages & (VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                                          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT));
                };
                for (uint32_t i = 0; i < info->bufferMemoryBarrierCount; ++i) {
                    const auto &barrier = info->pBufferMemoryBarriers[i];
                    check(barrier.srcAccessMask, barrier.srcStageMask, active->storageSources);
                    check(barrier.dstAccessMask, barrier.dstStageMask, active->storageDestinations);
                }
                for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
                    const auto &barrier = info->pImageMemoryBarriers[i];
                    check(barrier.srcAccessMask, barrier.srcStageMask, active->storageSources);
                    check(barrier.dstAccessMask, barrier.dstStageMask, active->storageDestinations);
                }
            }
            active->saved.vkCmdPipelineBarrier2(command, info);
        }
        static void VKAPI_PTR UpdateDescriptors(
            VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet *writes, uint32_t copyCount, const VkCopyDescriptorSet *copies)
        {
            for (uint32_t i = 0; i < writeCount; ++i)
                active->descriptorWrites += writes[i].descriptorCount;
            active->saved.vkUpdateDescriptorSets(device, writeCount, writes, copyCount, copies);
        }
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
        static VkResult VKAPI_PTR WriteResourceDescriptors(VkDevice                           device,
                                                           uint32_t                           resourceCount,
                                                           const VkResourceDescriptorInfoEXT *resources,
                                                           const VkHostAddressRangeEXT       *descriptors)
        {
            active->descriptorWrites += resourceCount;
            return active->saved.vkWriteResourceDescriptorsEXT(device, resourceCount, resources, descriptors);
        }
#endif
        static VkResult VKAPI_PTR CreateRenderPass(VkDevice                       device,
                                                   const VkRenderPassCreateInfo2 *info,
                                                   const VkAllocationCallbacks   *allocator,
                                                   VkRenderPass                  *output)
        {
            active->subpassCounts.push_back(info->subpassCount);
            active->scopeLoads.push_back(info->pAttachments[0].loadOp);
            active->scopeStores.push_back(info->pAttachments[0].storeOp);
            EXPECT_GE(info->dependencyCount, info->subpassCount + 1);
            for (uint32_t i = 1; i < info->subpassCount; ++i) {
                const auto &dependency = info->pDependencies[i];
                EXPECT_EQ(dependency.srcSubpass, i - 1);
                EXPECT_EQ(dependency.dstSubpass, i);
                EXPECT_TRUE(dependency.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                EXPECT_TRUE(dependency.dstAccessMask & VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
            }
            return active->saved.vkCreateRenderPass2(device, info, allocator, output);
        }
        static VkResult VKAPI_PTR CreatePipelines(VkDevice                            device,
                                                  VkPipelineCache                     cache,
                                                  uint32_t                            count,
                                                  const VkGraphicsPipelineCreateInfo *infos,
                                                  const VkAllocationCallbacks        *allocator,
                                                  VkPipeline                         *output)
        {
            ++active->pipelineAttempts;
            const bool fail =
                active->pipelineFailure != VK_SUCCESS && (!active->failPipelineAttempt || active->pipelineAttempts == active->failPipelineAttempt);
            for (uint32_t i = 0; i < count; ++i) {
                const void *pNext = infos[i].pNext;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (pNext && static_cast<const VkBaseInStructure *>(pNext)->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
                    pNext = static_cast<const VkBaseInStructure *>(pNext)->pNext;
                }
#endif
                if (infos[i].renderPass) {
                    ++active->renderPassPipelines;
                    active->pipelineSubpasses.push_back(infos[i].subpass);
                    EXPECT_EQ(pNext, nullptr);
                } else {
                    ++active->dynamicPipelines;
                    CheckRenderingInfo(pNext);
                }
                if (fail)
                    output[i] = VK_NULL_HANDLE;
            }
            if (fail)
                return active->pipelineFailure;
            return active->saved.vkCreateGraphicsPipelines(device, cache, count, infos, allocator, output);
        }
        static void CheckRenderingInfo(const void *next)
        {
            ASSERT_NE(next, nullptr);
            EXPECT_EQ(static_cast<const VkBaseInStructure *>(next)->sType, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        }
        static VkResult VKAPI_PTR CreateComputePipelines(VkDevice                           device,
                                                         VkPipelineCache                    cache,
                                                         uint32_t                           count,
                                                         const VkComputePipelineCreateInfo *infos,
                                                         const VkAllocationCallbacks       *allocator,
                                                         VkPipeline                        *output)
        {
            ++active->computePipelineAttempts;
            if (active->computePipelineFailure != VK_SUCCESS) {
                std::fill_n(output, count, VK_NULL_HANDLE);
                return active->computePipelineFailure;
            }
            return active->saved.vkCreateComputePipelines(device, cache, count, infos, allocator, output);
        }
        static void VKAPI_PTR DestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *allocator)
        {
            ++active->pipelinesDestroyed;
            active->saved.vkDestroyPipeline(device, pipeline, allocator);
        }
        static VkResult VKAPI_PTR CreateFramebuffer(VkDevice                       device,
                                                    const VkFramebufferCreateInfo *info,
                                                    const VkAllocationCallbacks   *allocator,
                                                    VkFramebuffer                 *output)
        {
            if (active->framebufferFailure != VK_SUCCESS) {
                *output = VK_NULL_HANDLE;
                return active->framebufferFailure;
            }
            const auto result = active->saved.vkCreateFramebuffer(device, info, allocator, output);
            if (result == VK_SUCCESS)
                active->framebuffers.emplace_back(info->renderPass, *output);
            return result;
        }
        static void VKAPI_PTR DestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks *allocator)
        {
            ++active->framebuffersDestroyed;
            active->saved.vkDestroyFramebuffer(device, framebuffer, allocator);
        }
        static void VKAPI_PTR DestroyRenderPass(VkDevice device, VkRenderPass renderPass, const VkAllocationCallbacks *allocator)
        {
            ++active->renderPassesDestroyed;
            active->saved.vkDestroyRenderPass(device, renderPass, allocator);
        }
        static void VKAPI_PTR DestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks *allocator)
        {
            ++active->samplersDestroyed;
            active->saved.vkDestroySampler(device, sampler, allocator);
        }
        VulkanDeviceFunctions                              &fn;
        VulkanDeviceFunctions                               saved;
        const std::thread::id                               coordinator   = std::this_thread::get_id();
        uint32_t                                            dynamicBegins = 0, renderPassBegins = 0, dynamicPipelines = 0, renderPassPipelines = 0;
        uint32_t                                            pipelinesDestroyed = 0, renderPassesDestroyed = 0, framebuffersDestroyed = 0;
        uint32_t                                            samplersDestroyed = 0;
        VkResult                                            pipelineFailure = VK_SUCCESS, framebufferFailure = VK_SUCCESS;
        VkResult                                            computePipelineFailure  = VK_SUCCESS;
        uint32_t                                            computePipelineAttempts = 0;
        bool                                                insideScope          = false;
        bool                                                inspectStorageStages = false;
        uint32_t                                            storageSources = 0, storageDestinations = 0;
        uint32_t                                            rasterStorageReads   = 0;
        VkAccessFlags2                                      rasterStorageSources = 0;
        uint32_t                                            descriptorWrites     = 0;
        uint32_t                                            subpassTransitions = 0, pipelineAttempts = 0, failPipelineAttempt = 0;
        std::vector<uint32_t>                               subpassCounts, pipelineSubpasses;
        std::vector<VkAttachmentLoadOp>                     scopeLoads;
        std::vector<VkAttachmentStoreOp>                    scopeStores;
        std::vector<std::pair<VkRenderPass, VkFramebuffer>> framebuffers;
        static inline NativeProbe                          *active = nullptr;
    };

    struct RecordingProbe {
        enum class Fault { NONE, WORKER_RESET, WORKER_ALLOCATE, WORKER_BEGIN, PRIMARY_BEGIN, PRIMARY_END };
        explicit RecordingProbe(VulkanDevice &device) : fn(const_cast<VulkanDeviceFunctions &>(device.GetDeviceFn())), saved(fn)
        {
            active                      = this;
            fn.vkAllocateCommandBuffers = Allocate;
            fn.vkResetCommandPool       = Reset;
            fn.vkBeginCommandBuffer     = Begin;
            fn.vkEndCommandBuffer       = End;
            fn.vkCmdDraw                = Draw;
            fn.vkCmdExecuteCommands     = Execute;
            fn.vkDestroyCommandPool     = DestroyPool;
            fn.vkQueueWaitIdle          = WaitIdle;
            fn.vkQueueSubmit2           = Submit;
            fn.vkResetFences            = ResetFences;
            fn.vkGetFenceStatus         = Query;
        }
        ~RecordingProbe()
        {
            fn     = saved;
            active = nullptr;
        }
        struct Command {
            VkCommandPool pool      = VK_NULL_HANDLE;
            uint32_t      first     = UINT32_MAX;
            bool          recording = false;
        };
        static VkResult VKAPI_PTR Allocate(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *output)
        {
            if (info->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY && active->Fail(Fault::WORKER_ALLOCATE))
                return active->faultResult;
            const auto result = active->saved.vkAllocateCommandBuffers(device, info, output);
            if (result == VK_SUCCESS && info->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) {
                std::lock_guard lock(active->mutex);
                for (uint32_t i = 0; i < info->commandBufferCount; ++i)
                    active->commands[output[i]].pool = info->commandPool;
            }
            return result;
        }
        static VkResult VKAPI_PTR Reset(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
        {
            if (std::this_thread::get_id() != active->coordinator && active->Fail(Fault::WORKER_RESET))
                return active->faultResult;
            {
                std::lock_guard lock(active->mutex);
                EXPECT_FALSE(active->protectedPools.contains(pool));
                for (const auto &[command, info] : active->commands)
                    if (info.pool == pool)
                        EXPECT_FALSE(info.recording);
            }
            return active->saved.vkResetCommandPool(device, pool, flags);
        }
        static VkResult VKAPI_PTR Begin(VkCommandBuffer command, const VkCommandBufferBeginInfo *info)
        {
            if (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) {
                if (active->Fail(Fault::WORKER_BEGIN))
                    return active->faultResult;
                std::unique_lock lock(active->mutex);
                auto            &entry = active->commands.at(command);
                EXPECT_FALSE(entry.recording);
                entry.recording   = true;
                entry.first       = UINT32_MAX;
                const auto thread = std::this_thread::get_id();
                EXPECT_NE(thread, active->coordinator);
                auto [owner, inserted] = active->poolOwners.emplace(entry.pool, thread);
                EXPECT_TRUE(inserted || owner->second == thread);
                active->threads.insert(thread);
                ++active->arrivals;
                active->maxConcurrent = std::max(active->maxConcurrent, ++active->concurrent);
                EXPECT_NE(info->pInheritanceInfo, nullptr);
                const auto &inheritance = *info->pInheritanceInfo;
                const void *inhNext     = inheritance.pNext;
#ifdef VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME
                if (inhNext && static_cast<const VkBaseInStructure *>(inhNext)->sType ==
                                   VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT) {
                    inhNext = static_cast<const VkBaseInStructure *>(inhNext)->pNext;
                }
#endif
                if (inheritance.renderPass) {
                    EXPECT_NE(inheritance.framebuffer, VK_NULL_HANDLE);
                    EXPECT_EQ(inhNext, nullptr);
                } else {
                    const auto *rendering = static_cast<const VkCommandBufferInheritanceRenderingInfo *>(inhNext);
                    EXPECT_NE(rendering, nullptr);
                    if (rendering) {
                        EXPECT_EQ(rendering->sType, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
                        EXPECT_EQ(rendering->flags, 0u);
                        EXPECT_EQ(rendering->colorAttachmentCount, 1u);
                        EXPECT_EQ(*rendering->pColorAttachmentFormats, VK_FORMAT_R8G8B8A8_UNORM);
                    }
                }
                active->changed.notify_all();
                if (active->gateBegin && active->arrivals <= 2)
                    EXPECT_TRUE(active->changed.wait_for(lock, 5s, [] { return active->arrivals >= 2; }));
            } else {
                EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
                ++active->primaryBegins;
                if (active->Fail(Fault::PRIMARY_BEGIN))
                    return active->faultResult;
            }
            return active->saved.vkBeginCommandBuffer(command, info);
        }
        static void VKAPI_PTR Draw(VkCommandBuffer command, uint32_t vertices, uint32_t instances, uint32_t firstVertex, uint32_t firstInstance)
        {
            {
                std::unique_lock lock(active->mutex);
                if (auto found = active->commands.find(command); found != active->commands.end()) {
                    if (found->second.first == UINT32_MAX)
                        found->second.first = firstInstance;
                    if (active->reverseFirst && firstInstance == 0)
                        EXPECT_TRUE(active->changed.wait_for(lock, 5s, [] { return active->finished > 0; }));
                }
            }
            active->saved.vkCmdDraw(command, vertices, instances, firstVertex, firstInstance);
        }
        static VkResult VKAPI_PTR End(VkCommandBuffer command)
        {
            std::unique_lock lock(active->mutex);
            auto             found = active->commands.find(command);
            if (found == active->commands.end()) {
                if (active->Fail(Fault::PRIMARY_END))
                    return active->faultResult;
                return active->saved.vkEndCommandBuffer(command);
            }
            const auto first = found->second.first;
            if (active->holdEnd && first != 0)
                EXPECT_TRUE(active->changed.wait_for(lock, 5s, [] { return active->release; }));
            found->second.recording = false;
            --active->concurrent;
            ++active->finished;
            active->completedOrder.push_back(first);
            active->changed.notify_all();
            if (auto error = active->endFailures.find(first); error != active->endFailures.end())
                return error->second;
            if (active->failFirstEnd && first == 0)
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            return active->saved.vkEndCommandBuffer(command);
        }
        static void VKAPI_PTR Execute(VkCommandBuffer command, uint32_t count, const VkCommandBuffer *secondary)
        {
            EXPECT_EQ(std::this_thread::get_id(), active->coordinator);
            {
                std::lock_guard lock(active->mutex);
                for (uint32_t i = 0; i < count; ++i) {
                    const auto &entry = active->commands.at(secondary[i]);
                    EXPECT_FALSE(entry.recording);
                    active->executedOrder.push_back(entry.first);
                    active->executedCommands.push_back(secondary[i]);
                }
            }
            active->saved.vkCmdExecuteCommands(command, count, secondary);
        }
        void Release()
        {
            std::lock_guard lock(mutex);
            release = true;
            changed.notify_all();
        }
        bool Fail(Fault point)
        {
            return fault == point && !injected.exchange(true, std::memory_order_relaxed);
        }
        static void VKAPI_PTR DestroyPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *allocator)
        {
            {
                std::lock_guard lock(active->mutex);
                EXPECT_EQ(active->concurrent, 0u);
                if (active->requireGpuWait)
                    EXPECT_TRUE(active->idleComplete);
                ++active->poolsDestroyed;
            }
            active->saved.vkDestroyCommandPool(device, pool, allocator);
        }
        static VkResult VKAPI_PTR WaitIdle(VkQueue queue)
        {
            {
                std::unique_lock lock(active->mutex);
                EXPECT_EQ(active->concurrent, 0u);
                active->idleEntered = true;
                active->changed.notify_all();
                if (active->holdIdle)
                    EXPECT_TRUE(active->changed.wait_for(lock, 5s, [] { return active->releaseIdle; }));
            }
            const auto      result = active->saved.vkQueueWaitIdle(queue);
            std::lock_guard lock(active->mutex);
            active->idleComplete = true;
            return result;
        }
        static VkResult VKAPI_PTR Submit(VkQueue queue, uint32_t count, const VkSubmitInfo2 *info, VkFence fence)
        {
            ++active->submitCalls;
            return active->submitResult == VK_SUCCESS ? active->saved.vkQueueSubmit2(queue, count, info, fence) : active->submitResult;
        }
        static VkResult VKAPI_PTR ResetFences(VkDevice device, uint32_t count, const VkFence *fences)
        {
            ++active->fenceResets;
            return active->fenceResetResult == VK_SUCCESS ? active->saved.vkResetFences(device, count, fences) : active->fenceResetResult;
        }
        static VkResult VKAPI_PTR Query(VkDevice device, VkFence fence)
        {
            return active->queryResult == VK_SUCCESS ? active->saved.vkGetFenceStatus(device, fence) : active->queryResult;
        }
        VulkanDeviceFunctions                   &fn;
        VulkanDeviceFunctions                    saved;
        const std::thread::id                    coordinator = std::this_thread::get_id();
        std::mutex                               mutex;
        std::condition_variable                  changed;
        std::map<VkCommandBuffer, Command>       commands;
        std::map<VkCommandPool, std::thread::id> poolOwners;
        std::set<std::thread::id>                threads;
        std::set<VkCommandPool>                  protectedPools;
        std::vector<uint32_t>                    completedOrder, executedOrder;
        std::vector<VkCommandBuffer>             executedCommands;
        uint32_t                                 arrivals = 0, finished = 0, concurrent = 0, maxConcurrent = 0, primaryBegins = 0;
        bool                                     gateBegin = false, reverseFirst = false, holdEnd = false, failFirstEnd = false, release = false;
        Fault                                    fault        = Fault::NONE;
        VkResult                                 faultResult  = VK_ERROR_OUT_OF_HOST_MEMORY;
        VkResult                                 submitResult = VK_SUCCESS, fenceResetResult = VK_SUCCESS, queryResult = VK_SUCCESS;
        std::atomic_bool                         injected{false};
        std::map<uint32_t, VkResult>             endFailures;
        uint32_t                                 poolsDestroyed = 0, submitCalls = 0, fenceResets = 0;
        bool                                     requireGpuWait = false, idleEntered = false, idleComplete = false, holdIdle = false;
        bool                                     releaseIdle = false;
        static inline RecordingProbe            *active      = nullptr;
    };

    FrameCollectResult AwaitEncoding(IRenderBackend &context, const EncodingTicket &ticket)
    {
        const auto start    = std::chrono::steady_clock::now();
        const auto deadline = start + 5s;
        auto       result   = context.TryCollectEncode(ticket);
        while (std::holds_alternative<FramePending>(result) && std::chrono::steady_clock::now() < deadline) {
            gputest::PollWait(start);
            result = context.TryCollectEncode(ticket);
        }
        return result;
    }

    class CustomComputeEncoder final : public FrameCustomPassEncoder {
    public:
        Device                                        *device = nullptr;
        ShaderPtr                                      shader;
        CounterPtr<ComputePipeline>                    pipeline;
        mutable std::mutex                             mutex;
        mutable std::vector<CounterPtr<ResourceGroup>> retainedGroups;
        FrameOperationResult                           Encode(FrameCustomPassContext &context) const noexcept override
        {
            if (!device || !shader || !pipeline || context.buffers.empty())
                return FrameError{FrameErrorCode::INVALID_STATE, "Custom compute context incomplete"};
            CounterPtr<ResourceGroup> group(device->CreateResourceGroup({shader.Get(), 0}));
            if (!group)
                return FrameError{FrameErrorCode::OUT_OF_MEMORY, "Custom compute group allocation failed"};
            auto descriptor = group->CreateEncoder();
            if (!descriptor || !descriptor->WriteBuffer(0, context.buffers[0], 0, 64, 0) || !descriptor->End())
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Custom compute descriptor encoding failed"};
            auto encoder = context.command.CreateComputeEncoder();
            encoder->BindPipeline(pipeline.Get());
            encoder->BindResourceGroup(0, group.Get());
            encoder->Dispatch(4, 1, 1);
            std::lock_guard lock(mutex);
            retainedGroups.push_back(std::move(group));
            return FrameOperationComplete{};
        }
    };
    class VulkanFrameCompilerFixture : public testing::TestWithParam<TestVulkanMode> {
    protected:
        void SetUp() override
        {
            const bool requestDynamic = GetParam() == TestVulkanMode::DYNAMIC_RENDERING;
            device                    = static_cast<VulkanDevice *>(gputest::AcquireSharedDevice(API::VULKAN, requestDynamic));
            ASSERT_TRUE(device);
            EXPECT_EQ(device->IsDynamicRenderingRequested(), requestDynamic);
            if (!requestDynamic)
                ASSERT_FALSE(device->IsDynamicRenderingEnabled());
            ResetContext(2, 1, 2);
        }
        void TearDown() override
        {
            context.reset();
            pool.reset();
            gputest::ReleaseSharedDevice(device);
            device = nullptr;
        }
        void ResetContext(uint32_t slots, uint32_t workers, uint32_t budget, bool gpuProfiling = false)
        {
            context.reset();
            pool = workers > 1 ? std::make_unique<ThreadPool>(workers) : nullptr;
            RenderBackendInit info{};
            info.inflightFrames       = slots;
            info.maxRecordingsPerSlot = budget;
            info.gpuProfiling         = gpuProfiling;
            context = CreateTestBackend(*device, info);
            ASSERT_TRUE(context);
        }
        ShaderHandle ShaderOf(bool green = false)
        {
            return CompileGpuGraphicsShader(*context, kGpuFullscreenSource, "VSMain", green ? "Green" : "Red");
        }
        FrameGraphImage ImageOf()
        {
            FrameGraphImage image;
            image.descriptor.format = PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {8, 8, 1};
            image.descriptor.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC | ImageUsageFlagBit::TRANSFER_DST;
            image.image             = CreateBackendImage(*context, image.descriptor);
            return image;
        }
        BufferHandle BufferOf(BufferUsageFlagBit usage, uint64_t size = 256)
        {
            return CreateBackendBuffer(*context, size, usage, MemoryType::CPU_ONLY);
        }
        BufferHandle StorageBufferOf()
        {
            return CreateBackendBuffer(*context, 64, BufferUsageFlagBit::STORAGE | BufferUsageFlagBit::TRANSFER_SRC, MemoryType::GPU_ONLY);
        }
        ShaderHandle ComputeShaderOf()
        {
            return CompileGpuComputeShader(*context, kGpuComputeSource, "CSMain");
        }
        std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle> ComputeReadbackGraph(ShaderHandle shader)
        {
            FrameGraphBuilder builder;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
            const auto source =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, StorageBufferOf(), CopyBufferState::COMMON, CopyBufferState::COMMON, false));
            auto       readback = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
            const auto target =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            FrameComputePass pass;
            pass.shader   = shader;
            pass.dispatch = CmdDispatch{4, 1, 1};
            ComputeBindingDraft bindings;
            bindings.buffers.push_back({0, 0, {source, 0, 64}, 0, FrameAccessMode::WRITE});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(pass, std::move(bindings))));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(pass))));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({source, target, 0, 0, 64})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({target, 0, 64})));
            return {std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), readback};
        }
        FrameGraphImage StorageImageOf()
        {
            FrameGraphImage image;
            image.descriptor.format = PixelFormat::RGBA8_UNORM;
            image.descriptor.extent = {8, 8, 1};
            image.descriptor.usage  = ImageUsageFlagBit::STORAGE | ImageUsageFlagBit::SAMPLED | ImageUsageFlagBit::TRANSFER_SRC;
            image.image             = CreateBackendImage(*context, image.descriptor);
            return image;
        }
        ShaderHandle ComputeImageShaderOf()
        {
            return CompileGpuComputeShader(*context, kGpuComputeImageSource, "CSMain");
        }
        ShaderHandle SampleShaderOf()
        {
            return CompileGpuGraphicsShader(*context, kGpuSampleSource, "VSMain", "PSMain");
        }
        BackendFrameSlot Begin()
        {
            auto result = context->BeginFrameSlot();
            if (auto *lease = std::get_if<BackendFrameSlot>(&result))
                return *lease;
            ADD_FAILURE() << "No slot";
            return {};
        }
        std::shared_ptr<const FrozenFrameGraph> ClearGraph()
        {
            FrameGraphBuilder builder;
            auto              image  = std::get<GraphImageHandle>(builder.Import(ImageOf()));
            const auto        shader = ShaderOf();
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
            FrameRasterPass pass;
            pass.color = image;
            pass.draws.push_back({shader, {}, {3, 1, 0, 0}, {}});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(image)));
            return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        }
        void AwaitCompletions(size_t count)
        {
            const auto start     = std::chrono::steady_clock::now();
            const auto deadline  = start + 5s;
            size_t     completed = 0;
            while (completed < count && std::chrono::steady_clock::now() < deadline) {
                std::array<FrameCompletion, 2> output;
                const auto                     received = context->PollCompletedFrames(output);
                for (size_t i = 0; i < received; ++i)
                    EXPECT_EQ(output[i].status, FrameCompletionStatus::COMPLETE);
                completed += received;
                if (!received)
                    gputest::PollWait(start);
            }
            EXPECT_EQ(completed, count);
        }
        BufferHandle Readback(FrameGraphBuilder &builder, GraphImageHandle image)
        {
            auto buffer = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
            auto target =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buffer, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            BufferImageCopy region{};
            region.subRange.layers = 1;
            region.imageExtent     = {8, 8, 1};
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
                builder.Copy(BufferImageCopyPass{target, image, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 256})));
            return buffer;
        }
        std::pair<std::shared_ptr<const FrozenFrameGraph>, BufferHandle> FragmentGraph()
        {
            FrameGraphBuilder builder;
            const auto        image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
            const auto        red = ShaderOf(), green = ShaderOf(true);
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
            FrameRasterPass raster;
            raster.color = image;
            // Three fragments overwrite one another; only the last (green) may determine the left half.
            for (uint32_t i = 0; i < 65; ++i)
                raster.draws.push_back({i == 64 ? green : red, {}, {3, 1, 0, i}, {}});
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
            for (uint32_t i = 65; i < 70; ++i) {
                FrameRasterPass next;
                next.color = image;
                next.load  = LoadOp::LOAD;
                next.draws.push_back({i == 69 ? red : green, {}, {3, 1, 0, i}, {{4, 0}, {4, 8}}});
                EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(next))));
            }
            auto buffer = Readback(builder, image);
            return {std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()), buffer};
        }
        std::vector<CompletedReadback> Execute(const std::shared_ptr<const FrozenFrameGraph>          &graph,
                                               const std::function<void(const VulkanCompiledFrame &)> &inspect   = {},
                                               std::span<const ReadbackRequest>                        readbacks = {})
        {
            auto compiled = context->CompileFrame(Begin(), graph);
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                << (std::holds_alternative<FrameError>(compiled) ? std::get<FrameError>(compiled).message : "");
            if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
                return {};
            auto        plan   = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
            const auto *native = static_cast<const VulkanCompiledFrame *>(plan.get());
            EXPECT_NE(native, nullptr);
            if (inspect && native)
                inspect(*native);
            auto dispatch = context->DispatchEncode(plan, pool.get());
            EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatch));
            if (!std::holds_alternative<EncodingTicket>(dispatch))
                return {};
            auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatch));
            EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            if (!std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected))
                return {};
            auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, readbacks)));
            AwaitCompletions(1);
            return context->ConsumeCompletedReadbacks();
        }
        static std::vector<uint8_t> ExtractReadback(const std::vector<CompletedReadback> &readbacks, uint64_t requestId = 1)
        {
            for (const auto &item : readbacks) {
                if (item.requestId == requestId) {
                    EXPECT_TRUE(item.succeeded) << item.error.message;
                    return item.payload;
                }
            }
            ADD_FAILURE() << "Missing completed readback requestId=" << requestId;
            return {};
        }
        VulkanDevice                   *device = nullptr;
        std::unique_ptr<ThreadPool>     pool;
        std::unique_ptr<IRenderBackend> context;
    };
    class VulkanFrameCompilerComputeFixture : public VulkanFrameCompilerFixture {};
} // namespace

TEST_P(VulkanFrameCompilerFixture, FullscreenGeneratedTriangleReadsBackThroughOwnCompiler)
{
    FrameGraphBuilder builder;
    auto              image  = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const auto        shader = ShaderOf();
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass pass;
    pass.color = image;
    pass.draws.push_back({shader, {}, {3, 1, 0, 0}, {}});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Fullscreen(std::move(pass))));
    auto       readback = Readback(builder, image);
    auto       graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(graph, {}, std::span{&req, 1});
    const auto pixels   = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 255);
        EXPECT_EQ(pixels[i * 4 + 1], 0);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_P(VulkanFrameCompilerFixture, IndirectDrawUsesEnabledFeaturesAndNativeCountLimit)
{
    if (!device->GetFeature().multiDrawIndirect || !device->GetFeature().firstInstanceIndirect || device->GetLimits().maxDrawIndirectCount < 2)
        GTEST_SKIP() << "Device does not expose indirect multi-draw with base instance";
    FrameGraphBuilder                  builder;
    const auto                         image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const std::array<CmdDrawLinear, 2> commands{{{3, 1, 0, 5}, {3, 1, 0, 6}}};
    auto                               arguments = CreateBackendBuffer(*context, sizeof(commands), BufferUsageFlagBit::INDIRECT, MemoryType::CPU_TO_GPU);
    ASSERT_TRUE(arguments.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(arguments, 0, std::as_bytes(std::span{commands}))));
    const auto argumentHandle =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, arguments, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
    const auto shader = ShaderOf();
    ASSERT_TRUE(shader.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass pass;
    pass.color = image;
    RasterDraw draw;
    draw.shader   = shader;
    draw.indirect = RasterIndirectDraw{{argumentHandle, 0, sizeof(commands)}, 2, 0};
    pass.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    auto       readback = Readback(builder, image);
    const auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());

    auto      &limits           = const_cast<VkPhysicalDeviceLimits &>(device->GetLimits());
    const auto originalLimit    = limits.maxDrawIndirectCount;
    limits.maxDrawIndirectCount = 1;
    const auto lease            = Begin();
    auto       rejected         = context->CompileFrame(lease, graph);
    limits.maxDrawIndirectCount = originalLimit;
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_ARGUMENT);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    const auto req    = MakeBufferReadback(readback, 256);
    const auto rbs    = Execute(graph, {}, std::span{&req, 1});
    const auto pixels = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 255);
        EXPECT_EQ(pixels[i * 4 + 1], 0);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, ComputeUniformOffsetsAreIndependentOfDeclarationOrder)
{
    for (const bool dynamic : {false, true}) {
        const auto shader = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain", ComputeUniformPolicies(dynamic));
        ASSERT_TRUE(shader.IsValid());
        auto [graph, readback] = ComputeUniformGraph(*context, shader, dynamic);
        ASSERT_TRUE(graph);
        const auto req   = MakeBufferReadback(readback, 16);
        const auto rbs   = Execute(graph, {}, std::span{&req, 1});
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 16u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], 81u + i);
    }
}

TEST_P(VulkanFrameCompilerFixture, GpuProducedStorageCombinesVertexAndShaderReadSynchronization)
{
    for (const bool computeProducer : {false, true}) {
        auto [graph, readback] = RasterStorageGraph(*context, computeProducer);
        ASSERT_TRUE(graph);
        ASSERT_TRUE(readback.IsValid());
        NativeProbe probe(*device);
        const auto  req = MakeBufferReadback(readback, 256);
        const auto  rbs = Execute(graph, {}, std::span{&req, 1});
        EXPECT_EQ(probe.rasterStorageReads, 1u);
        EXPECT_TRUE(probe.rasterStorageSources & (computeProducer ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT));
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        for (uint32_t i = 0; i < 64; ++i) {
            EXPECT_EQ(pixels[i * 4], 0);
            EXPECT_EQ(pixels[i * 4 + 1], 255);
            EXPECT_EQ(pixels[i * 4 + 2], 0);
            EXPECT_EQ(pixels[i * 4 + 3], 255);
        }
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, BindingGroupsReuseDescriptorsWhileDynamicOffsetsAndBaseRangesStayIndependent)
{
    for (uint32_t scenario = 0; scenario < 3; ++scenario) {
        const bool dynamic      = scenario == 1;
        const bool changedRange = scenario == 2;
        const auto shader       = CompileGpuComputeShader(*context, kGpuComputeUniformSource, "CSMain", ComputeUniformPolicies(dynamic));
        ASSERT_TRUE(shader.IsValid());
        auto [graph, readback] = RepeatedComputeUniformGraph(*context, shader, dynamic, changedRange);
        ASSERT_TRUE(graph);
        ASSERT_TRUE(readback.IsValid());
        NativeProbe probe(*device);
        const auto  req = MakeBufferReadback(readback, 16);
        const auto  rbs = Execute(graph, {}, std::span{&req, 1});
        const uint32_t expectedWrites = device->IsDescriptorHeapEnabled() ? ((dynamic || changedRange) ? 5u : 3u) : (changedRange ? 5u : 3u);
        EXPECT_EQ(probe.descriptorWrites, expectedWrites);
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 16u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], (dynamic || changedRange ? 117u : 81u) + i);
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, ComputeSamplersRemainPinnedAfterCpuGraphRelease)
{
    const auto shader     = CompileGpuComputeShader(*context, kGpuComputeSampleSource, "CSMain");
    const auto fillShader = ComputeImageShaderOf();
    const auto sampler    = CreateBackendSampler(*context);
    ASSERT_TRUE(shader.IsValid() && fillShader.IsValid() && sampler.IsValid());
    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, fillShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphSampler(builder, *context, sampler)));
    const auto image = std::get<GraphImageHandle>(builder.Import(StorageImageOf()));
    const auto storage =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, StorageBufferOf(), CopyBufferState::COMMON, CopyBufferState::COMMON, false));
    FrameComputePass    fill;
    ComputeBindingDraft fillBindings;
    fill.shader   = fillShader;
    fill.dispatch = CmdDispatch{8, 8, 1};
    fillBindings.images.push_back({0, 0, image, {}, FrameAccessMode::WRITE});
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(fill, std::move(fillBindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(fill))));
    FrameComputePass    sample;
    ComputeBindingDraft sampleBindings;
    sample.shader = shader;
    sampleBindings.images.push_back({0, 0, image, {}, FrameAccessMode::READ});
    sampleBindings.samplers.push_back({0, 1, sampler});
    sampleBindings.buffers.push_back({1, 0, {storage, 0, 4}, 0, FrameAccessMode::WRITE});
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(sample, std::move(sampleBindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(sample))));
    auto       readback = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
    const auto target =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy({storage, target, 0, 0, 4})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export({target, 0, 4})));
    NativeProbe                           probe(*device);
    auto                                  graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    std::weak_ptr<const FrozenFrameGraph> weak     = graph;
    auto                                  compiled = context->CompileFrame(Begin(), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroySampler(sampler)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroyShader(shader)));
    // Native sampler and compute pipeline remain pinned by the recorded frame after graph release and Destroy*().
    EXPECT_EQ(probe.samplersDestroyed, 0u);
    EXPECT_EQ(probe.pipelinesDestroyed, 0u);
    const auto req = MakeBufferReadback(readback, 4);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
    EXPECT_TRUE(weak.expired());
    AwaitCompletions(1);
    EXPECT_EQ(probe.samplersDestroyed, 1u);
    device->GetFrameComputePipelineCache().Clear();
    EXPECT_GE(probe.pipelinesDestroyed, 1u);
    const auto bytes = ExtractReadback(context->ConsumeCompletedReadbacks());
    ASSERT_EQ(bytes.size(), 4u);
    uint32_t value = 0;
    std::memcpy(&value, bytes.data(), sizeof(value));
    EXPECT_EQ(value, 255u);
}

TEST_P(VulkanFrameCompilerComputeFixture, ComputePipelinesReuseAcrossFramesAndRemainPinnedAfterCacheClear)
{
    const auto shader = ComputeShaderOf();
    ASSERT_TRUE(shader.IsValid());
    const auto [graph, readback] = ComputeReadbackGraph(shader);
    ASSERT_TRUE(graph && readback.IsValid());
    NativeProbe probe(*device);
    Execute(graph);
    Execute(graph, [&](const VulkanCompiledFrame &) {
        EXPECT_EQ(probe.computePipelineAttempts, 1u);
        device->GetFrameComputePipelineCache().Clear();
        EXPECT_EQ(probe.pipelinesDestroyed, 0u);
    });
    EXPECT_EQ(probe.pipelinesDestroyed, 1u);
    const auto req = MakeBufferReadback(readback, 16);
    const auto rbs = Execute(graph, {}, std::span{&req, 1});
    EXPECT_EQ(probe.computePipelineAttempts, 2u);
    const auto bytes = ExtractReadback(rbs);
    ASSERT_EQ(bytes.size(), 16u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], i + 7u);
}

TEST_P(VulkanFrameCompilerComputeFixture, ComputePipelineFailurePreservesNativeCauseAndDoesNotPoisonCache)
{
    const auto shader = ComputeShaderOf();
    ASSERT_TRUE(shader.IsValid());
    const auto [graph, readback] = ComputeReadbackGraph(shader);
    ASSERT_TRUE(graph);
    NativeProbe probe(*device);
    probe.computePipelineFailure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const auto lease             = Begin();
    auto       compiled          = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
    const auto &error = std::get<FrameError>(compiled);
    EXPECT_EQ(error.cause.code, GpuErrorCode::OUT_OF_MEMORY);
    EXPECT_EQ(error.cause.nativeCode, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    probe.computePipelineFailure = VK_SUCCESS;
    compiled                     = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    EXPECT_EQ(probe.computePipelineAttempts, 2u);
    std::get<std::unique_ptr<BackendCompiledFrame>>(compiled).reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    Execute(graph);
    EXPECT_EQ(probe.computePipelineAttempts, 2u);
}

TEST_P(VulkanFrameCompilerComputeFixture, DirectAndIndirectComputeStorageBufferWritesReadBack)
{
    for (const bool indirect : {false, true}) {
        SCOPED_TRACE(indirect ? "indirect" : "direct");
        FrameGraphBuilder builder;
        auto              storage = StorageBufferOf();
        const auto        source =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        auto       readback = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
        const auto target =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto computeShader = ComputeShaderOf();
        ASSERT_TRUE(computeShader.IsValid());
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        FrameComputePass    compute;
        ComputeBindingDraft computeBindings;
        compute.shader   = computeShader;
        compute.dispatch = CmdDispatch{4, 1, 1};
        if (indirect) {
            const CmdDispatch dispatch{4, 1, 1};
            const auto        upload = CreateBackendBuffer(*context, sizeof(dispatch), BufferUsageFlagBit::TRANSFER_SRC, MemoryType::CPU_TO_GPU);
            ASSERT_TRUE(upload.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{&dispatch, 1}))));
            const auto argumentBuffer =
                CreateBackendBuffer(*context, sizeof(dispatch), BufferUsageFlagBit::TRANSFER_DST | BufferUsageFlagBit::INDIRECT, MemoryType::GPU_ONLY);
            ASSERT_TRUE(argumentBuffer.IsValid());
            const auto from =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
            const auto to =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, argumentBuffer, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{from, to, 0, 0, sizeof(dispatch)})));
            compute.dispatch = ComputeIndirectDispatch{{to, 0, sizeof(dispatch)}};
        }
        computeBindings.buffers.push_back({0, 0, {source, 0, 64}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{source, target, 0, 0, 64})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 64})));
        auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto req   = MakeBufferReadback(readback, 64);
        const auto rbs   = Execute(graph, {}, std::span{&req, 1});
        const auto bytes = ExtractReadback(rbs);
        ASSERT_EQ(bytes.size(), 64u);
        uint32_t values[4]{};
        std::memcpy(values, bytes.data(), sizeof(values));
        for (uint32_t i = 0; i < 4; ++i)
            EXPECT_EQ(values[i], i + 7);
    }
}

TEST_P(VulkanFrameCompilerFixture, ComputeStorageImageIsSampledByRaster)
{
    FrameGraphBuilder builder;
    const auto        source        = std::get<GraphImageHandle>(builder.Import(StorageImageOf()));
    const auto        output        = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    const auto        computeShader = ComputeImageShaderOf();
    const auto        sampleShader  = SampleShaderOf();
    const auto        sampler       = CreateBackendSampler(*context);
    ASSERT_TRUE(computeShader.IsValid() && sampleShader.IsValid() && sampler.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, sampleShader)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphSampler(builder, *context, sampler)));
    FrameComputePass    compute;
    ComputeBindingDraft computeBindings;
    compute.shader   = computeShader;
    compute.dispatch = CmdDispatch{8, 8, 1};
    computeBindings.images.push_back({0, 0, source, {}, FrameAccessMode::WRITE});
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(compute, std::move(computeBindings))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(compute))));
    FrameRasterPass raster;
    raster.color = output;
    RasterDraw         draw;
    RasterBindingDraft drawBindings;
    draw.shader  = sampleShader;
    draw.command = {3, 1, 0, 0};
    drawBindings.images.push_back({0, 0, source, {}});
    drawBindings.samplers.push_back({0, 1, sampler});
    const auto refl = context->GetShaderReflection(sampleShader);
    ASSERT_TRUE(refl);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *refl, std::move(drawBindings))));
    raster.draws.push_back(std::move(draw));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));
    auto       readback = Readback(builder, output);
    auto       graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto req      = MakeBufferReadback(readback, 256);
    const auto rbs      = Execute(graph, {}, std::span{&req, 1});
    const auto pixels   = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (uint32_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 0);
        EXPECT_EQ(pixels[i * 4 + 1], 255);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
        EXPECT_EQ(pixels[i * 4 + 3], 255);
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, CustomReadsStorageImageAndBuffer)
{
    const auto function = CompileGpuFunction(*device, kGpuStorageReadSource, ShaderStageFlagBit::CS, "CSMain");
    ASSERT_TRUE(function);
    Shader::Descriptor desc{};
    desc.cs           = function.Get();
    const auto shader = ShaderPtr(device->CreateShader(desc));
    ASSERT_TRUE(shader);
    auto [graph, readback] = CustomStorageReadGraph(*device, *context, ComputeImageShaderOf(), ComputeShaderOf(), shader);
    ASSERT_TRUE(graph);
    NativeProbe probe(*device);
    probe.inspectStorageStages = true;
    const auto req             = MakeBufferReadback(readback, 16);
    const auto rbs             = Execute(graph, {}, std::span{&req, 1});
    EXPECT_GT(probe.storageSources, 0u);
    EXPECT_GT(probe.storageDestinations, 0u);
    const auto bytes = ExtractReadback(rbs);
    ASSERT_EQ(bytes.size(), 16u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], 262u + i);
}

TEST_P(VulkanFrameCompilerComputeFixture, CustomComputeWritesDeclaredBufferReadBack)
{
    const auto cs = CompileGpuFunction(*device, kGpuComputeSource, ShaderStageFlagBit::CS, "CSMain");
    ASSERT_TRUE(cs);
    Shader::Descriptor shaderDesc{};
    shaderDesc.cs = cs.Get();
    ShaderPtr shader(device->CreateShader(shaderDesc));
    ASSERT_TRUE(shader);
    ComputePipeline::Descriptor pipelineDesc{};
    pipelineDesc.cs = shader.Get();
    CounterPtr<ComputePipeline> pipeline(device->CreatePipelineState(pipelineDesc));
    ASSERT_TRUE(pipeline);

    FrameGraphBuilder builder;
    auto              storage = StorageBufferOf();
    const auto        declared =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, storage, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
    auto callback      = std::make_shared<CustomComputeEncoder>();
    callback->device   = device;
    callback->shader   = shader;
    callback->pipeline = pipeline;
    auto       readback = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
    const auto target =
        std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
    FrameCustomPass custom{"custom compute"};
    custom.encoder = callback;
    custom.buffers.push_back({0, 0, {declared, 0, 64}, 0, FrameAccessMode::WRITE, FrameBufferBindingKind::STORAGE});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(custom))));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferCopyPass{declared, target, 0, 0, 64})));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{target, 0, 64})));
    auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto req   = MakeBufferReadback(readback, 64);
    const auto rbs   = Execute(graph, {}, std::span{&req, 1});
    const auto bytes = ExtractReadback(rbs);
    ASSERT_EQ(bytes.size(), 64u);
    uint32_t values[4]{};
    std::memcpy(values, bytes.data(), sizeof(values));
    for (uint32_t i = 0; i < 4; ++i)
        EXPECT_EQ(values[i], i + 7);
}

TEST_P(VulkanFrameCompilerComputeFixture, InvalidResourceOwnersAndImageDescriptorsDoNotConsumeLease)
{
    const auto [graph, readback] = FragmentGraph();
    const auto lease             = Begin();
    const auto foreignEpoch      = context->GetDeviceEpoch() + 1;
    for (uint32_t invalid = 0; invalid < 4; ++invalid) {
        auto data = graph->GetData();
        switch (invalid) {
        case 0: data.buffers[0].buffer = BufferHandle{0, 1, foreignEpoch}; break;
        case 1: data.images[0].image = ImageHandle{0, 1, foreignEpoch}; break;
        case 2: {
            const ShaderHandle foreign{0, 1, foreignEpoch};
            const ShaderHandle orig = std::get<FrameRasterPass>(data.passes[0]).draws[0].shader;
            std::get<FrameRasterPass>(data.passes[0]).draws[0].shader = foreign;
            for (const auto &meta : data.shaders) {
                if (meta.handle == orig) {
                    data.shaders.push_back({foreign, meta.reflection});
                    break;
                }
            }
            break;
        }
        case 3: data.images[0].descriptor.usage |= ImageUsageFlagBit::SAMPLED; break;
        }
        auto compiled = context->CompileFrame(lease, std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        EXPECT_EQ(std::get<FrameError>(compiled).code, invalid < 3 ? FrameErrorCode::STALE_LEASE : FrameErrorCode::INVALID_ARGUMENT);
    }
    auto valid = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(valid));
    std::get<std::unique_ptr<BackendCompiledFrame>>(valid).reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerFixture, BothEncodersPreserveIntermediateContentsAndRetainNativeObjects)
{
    NativeProbe probe(*device);
    for (uint32_t round = 0; round < 3; ++round) {
        std::array<std::weak_ptr<const void>, 2> weak;
        for (uint32_t slot = 0; slot < 2; ++slot) {
            FrameGraphBuilder builder;
            auto              image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
            BufferImageCopy   region{};
            region.subRange.layers = 1;
            region.imageExtent     = {8, 8, 1};
            if (slot == 0) {
                auto upload = BufferOf(BufferUsageFlagBit::TRANSFER_SRC);
                ASSERT_TRUE(upload.IsValid());
                std::array<uint8_t, 256> pixels{};
                for (size_t i = 0; i < 64; ++i) {
                    pixels[i * 4] = pixels[i * 4 + 1] = 0;
                    pixels[i * 4 + 2] = pixels[i * 4 + 3] = 255;
                }
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->WriteHostBuffer(upload, 0, std::as_bytes(std::span{pixels}))));
                auto src =
                    std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, upload, CopyBufferState::HOST_WRITE, CopyBufferState::HOST_WRITE, true));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(BufferImageCopyPass{src, image, region})));
            }
            std::array<BufferHandle, 2> slotReadbacks{};
            for (uint32_t passIndex = 0; passIndex < 2; ++passIndex) {
                const auto shader = ShaderOf(passIndex == 1);
                ASSERT_TRUE(shader.IsValid());
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
                FrameRasterPass pass;
                pass.color = image;
                pass.load  = slot == 1 && passIndex == 0 ? LoadOp::CLEAR : LoadOp::LOAD;
                pass.clear = ClearValue{0.f, 0.f, 1.f, 1.f};
                RasterDraw draw{shader, {}, {3, 1, 0, 0}, {{int32_t(passIndex * 4), 0}, {4, 8}}};
                pass.draws.push_back(std::move(draw));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
                auto &readback = slotReadbacks[passIndex];
                readback       = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
                ASSERT_TRUE(readback.IsValid());
                auto dst =
                    std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
                    builder.Copy(BufferImageCopyPass{dst, image, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
                ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{dst, 0, 256})));
            }
            FrameRasterPass unused;
            unused.color = image;
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(unused))));
            auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
            weak[slot]    = TrackGraphGpuPayload(graph);
            auto analysis = AnalyzeFrameGraph(*graph);
            ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analysis));
            EXPECT_EQ(std::get<FrameGraphAnalysis>(analysis).livePasses.size(), slot == 0 ? 5u : 4u);
            const auto lease  = Begin();
            auto       result = context->CompileFrame(lease, graph);
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
            auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(result));
            EvictFrameCaches(*device);
            graph.reset();
            auto dispatched = context->DispatchEncode(plan, pool.get());
            ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
            EXPECT_FALSE(plan);
            auto collected = context->TryCollectEncode(std::get<EncodingTicket>(dispatched));
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
            auto                                 recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
            const std::array<ReadbackRequest, 2> reqs{MakeBufferReadback(slotReadbacks[0], 256, 0, slot * 2 + 1),
                                                      MakeBufferReadback(slotReadbacks[1], 256, 0, slot * 2 + 2)};
            ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, reqs)));
            EXPECT_FALSE(weak[slot].expired());
            EXPECT_EQ(probe.pipelinesDestroyed, round * 4);
        }
        AwaitCompletions(2);
        EXPECT_EQ(probe.pipelinesDestroyed, (round + 1) * 4);
        const auto completedReadbacks = context->ConsumeCompletedReadbacks();
        for (uint32_t slot = 0; slot < 2; ++slot) {
            EXPECT_TRUE(weak[slot].expired());
            for (uint32_t passIndex = 0; passIndex < 2; ++passIndex) {
                const auto pixels = ExtractReadback(completedReadbacks, slot * 2 + passIndex + 1);
                ASSERT_EQ(pixels.size(), 256u);
                for (uint32_t y = 0; y < 8; ++y)
                    for (uint32_t x = 0; x < 8; ++x) {
                        const size_t index = (y * 8 + x) * 4;
                        EXPECT_EQ(pixels[index], x < 4 ? 255 : 0);
                        EXPECT_EQ(pixels[index + 1], x >= 4 && passIndex == 1 ? 255 : 0);
                        EXPECT_EQ(pixels[index + 2], x >= 4 && passIndex == 0 ? 255 : 0);
                        EXPECT_EQ(pixels[index + 3], 255);
                    }
            }
        }
    }
    const bool renderPass = !device->IsDynamicRenderingEnabled();
    EXPECT_EQ(probe.renderPassBegins, renderPass ? 12u : 0u);
    EXPECT_EQ(probe.dynamicBegins, renderPass ? 0u : 12u);
    EXPECT_EQ(probe.renderPassPipelines, renderPass ? 12u : 0u);
    EXPECT_EQ(probe.dynamicPipelines, renderPass ? 0u : 12u);
    EXPECT_EQ(probe.renderPassesDestroyed, renderPass ? 12u : 0u);
    EXPECT_EQ(probe.framebuffersDestroyed, renderPass ? 12u : 0u);
}

TEST_P(VulkanFrameCompilerFixture, ParallelFragmentsOverlapAndMatchSerialAcrossTwoSlots)
{
    auto [serialGraph, serialBuffer] = FragmentGraph();
    const auto serialReq             = MakeBufferReadback(serialBuffer, 256);
    const auto serialRbs             = Execute(serialGraph, {}, std::span{&serialReq, 1});
    const auto reference             = ExtractReadback(serialRbs);
    ASSERT_EQ(reference.size(), 256u);
    ResetContext(2, 2, 16);
    NativeProbe    native(*device);
    RecordingProbe probe(*device);
    Finally        cleanup{[&] {
        probe.Release();
        context.reset();
    }};
    probe.gateBegin    = true;
    probe.reverseFirst = true;
    const std::vector<uint32_t> order{0, 32, 64};
    for (uint32_t frame = 0; frame < 2; ++frame) {
        auto [graph, buffer] = FragmentGraph();
        auto compiled        = context->CompileFrame(Begin(), graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto        plan  = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        const auto *typed = static_cast<const VulkanCompiledFrame *>(plan.get());
        ASSERT_EQ(typed->encodeTasks.size(), order.size());
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        const auto ticket = std::get<EncodingTicket>(dispatched);
        auto       wrong  = ticket;
        ++wrong.sessionId;
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(wrong)));
        auto collected = AwaitEncoding(*context, ticket);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
        ASSERT_EQ(probe.executedOrder.size(), (frame + 1) * order.size());
        EXPECT_TRUE(std::equal(order.begin(), order.end(), probe.executedOrder.begin() + frame * order.size()));
        std::set<VkCommandBuffer> commands(probe.executedCommands.begin() + frame * order.size(), probe.executedCommands.end());
        EXPECT_EQ(commands.size(), order.size());
        {
            std::lock_guard lock(probe.mutex);
            for (auto command : commands)
                probe.protectedPools.insert(probe.commands.at(command).pool);
        }
        const auto req = MakeBufferReadback(buffer, 256, 0, frame + 1);
        ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));
    }
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
    EXPECT_GE(probe.maxConcurrent, 2u);
    EXPECT_EQ(probe.threads.size(), 2u);
    EXPECT_NE(probe.completedOrder.front(), 0u);
    EXPECT_EQ(probe.primaryBegins, 2u);
    AwaitCompletions(2);
    const auto completedRbs = context->ConsumeCompletedReadbacks();
    for (uint32_t frame = 0; frame < 2; ++frame) {
        const auto pixels = ExtractReadback(completedRbs, frame + 1);
        EXPECT_EQ(pixels, reference);
    }
    for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 8; ++x) {
            EXPECT_EQ(reference[(y * 8 + x) * 4], x < 4 ? 0 : 255);
            EXPECT_EQ(reference[(y * 8 + x) * 4 + 1], x < 4 ? 255 : 0);
        }
    probe.protectedPools.clear();
    auto [thirdGraph, thirdBuf] = FragmentGraph();
    Execute(thirdGraph);
    EXPECT_EQ(probe.primaryBegins, 3u);
}

TEST_P(VulkanFrameCompilerFixture, ParallelFailureAndCancellationDrainBeforeReleasingLease)
{
    for (bool fail : {false, true}) {
        ResetContext(1, 2, 16);
        auto [graph, buffer]                       = FragmentGraph();
        std::weak_ptr<const FrozenFrameGraph> weak = graph;
        NativeProbe                           native(*device);
        RecordingProbe                        probe(*device);
        Finally                               cleanup{[&] {
            probe.Release();
            context.reset();
        }};
        probe.gateBegin     = true;
        probe.holdEnd       = true;
        probe.failFirstEnd  = fail;
        const auto lease    = Begin();
        auto       compiled = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        EvictFrameCaches(*device);
        graph.reset();
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        const auto ticket = std::get<EncodingTicket>(dispatched);
        {
            std::unique_lock lock(probe.mutex);
            ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.arrivals >= 2 && probe.finished >= 1; }));
        }
        EXPECT_TRUE(std::holds_alternative<FramePending>(context->TryCollectEncode(ticket)));
        EXPECT_FALSE(weak.expired());
        EXPECT_EQ(native.pipelinesDestroyed, 0u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(lease)));
        EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
        EXPECT_TRUE(std::holds_alternative<FramePending>(context->TryCollectEncode(ticket)));
        EXPECT_FALSE(weak.expired());
        probe.Release();
        auto collected = AwaitEncoding(*context, ticket);
        if (fail) {
            ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
            EXPECT_EQ(std::get<EncodingFailed>(collected).error.cause.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
        } else
            EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(collected));
        EXPECT_TRUE(weak.expired());
        EXPECT_EQ(native.pipelinesDestroyed, !device->IsDynamicRenderingEnabled() ? 7u : 2u);
        EXPECT_EQ(probe.primaryBegins, 0u);
        EXPECT_TRUE(probe.executedCommands.empty());
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
        probe.holdEnd      = false;
        probe.failFirstEnd = false;
        Execute(ClearGraph());
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, CustomFailureStopsEncodingAndPreservesDeviceLoss)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        bool                 fail  = true;
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            ++calls;
            if (fail)
                return FrameError{FrameErrorCode::ENCODE_FAILED, "Custom callback failed"};
            return FrameOperationComplete{};
        }
    };
    for (bool deviceLost : {false, true}) {
        ResetContext(1, 1, 16);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        if (deviceLost) {
            probe.fault       = RecordingProbe::Fault::PRIMARY_END;
            probe.faultResult = VK_ERROR_DEVICE_LOST;
        }
        auto first   = std::make_shared<Callback>();
        auto second  = std::make_shared<Callback>();
        second->fail = false;
        FrameGraphBuilder builder;
        for (const auto &callback : {first, second}) {
            FrameCustomPass pass;
            pass.encoder    = callback;
            pass.sideEffect = true;
            builder.Custom(std::move(pass));
        }
        const auto lease    = Begin();
        auto       compiled = context->CompileFrame(lease, std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        const auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
        const auto &error = std::get<EncodingFailed>(collected).error;
        if (deviceLost)
            EXPECT_EQ(error.cause.code, GpuErrorCode::DEVICE_LOST);
        else
            EXPECT_EQ(error.message, "Custom callback failed");
        EXPECT_EQ(first->calls, 1u);
        EXPECT_EQ(second->calls, 0u);
        EXPECT_EQ(probe.submitCalls, 0u);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, ResourceFreeCustomExecutes)
{
    class Callback final : public FrameCustomPassEncoder {
    public:
        mutable uint32_t     calls = 0;
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            ++calls;
            return FrameOperationComplete{};
        }
    };
    const auto        callback = std::make_shared<Callback>();
    FrameGraphBuilder builder;
    FrameCustomPass   pass;
    pass.encoder    = callback;
    pass.sideEffect = true;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(pass))));
    Execute(std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()));
    EXPECT_EQ(callback->calls, 1u);
}

TEST_P(VulkanFrameCompilerComputeFixture, DeviceLostInLaterFragmentCannotBeHiddenByEarlierFailure)
{
    ResetContext(1, 2, 16);
    NativeProbe    native(*device);
    RecordingProbe probe(*device);
    Finally        cleanup{[&] {
        probe.Release();
        context.reset();
    }};
    probe.gateBegin                                = true;
    probe.holdEnd                                  = true;
    probe.endFailures                              = {{0, VK_ERROR_OUT_OF_HOST_MEMORY}, {32, VK_ERROR_DEVICE_LOST}};
    auto [graph, buffer]                           = FragmentGraph();
    std::weak_ptr<const FrozenFrameGraph> weak     = graph;
    const auto                            lease    = Begin();
    auto                                  compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket = std::get<EncodingTicket>(dispatched);
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.arrivals >= 2 && probe.finished >= 1; }));
    }
    EXPECT_TRUE(std::holds_alternative<FramePending>(context->TryCollectEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_FALSE(weak.expired());
    probe.Release();
    auto collected = AwaitEncoding(*context, ticket);
    ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.cause.code, GpuErrorCode::DEVICE_LOST);
    EXPECT_EQ(std::get<EncodingFailed>(collected).error.cause.nativeCode, VK_ERROR_DEVICE_LOST);
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(probe.primaryBegins, 0u);
    EXPECT_EQ(probe.submitCalls, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
}

TEST_P(VulkanFrameCompilerFixture, NativeEncodingFaultsDrainWithoutSubmissionAndAllowRetry)
{
    using Fault = RecordingProbe::Fault;
    for (auto fault : {Fault::WORKER_RESET, Fault::WORKER_ALLOCATE, Fault::WORKER_BEGIN, Fault::NONE, Fault::PRIMARY_BEGIN, Fault::PRIMARY_END}) {
        SCOPED_TRACE(static_cast<int>(fault));
        ResetContext(1, 2, 16);
        NativeProbe    native(*device);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        probe.fault = fault;
        if (fault == Fault::NONE)
            probe.endFailures = {{32, VK_ERROR_OUT_OF_DEVICE_MEMORY}};
        auto [graph, buffer]                           = FragmentGraph();
        std::weak_ptr<const FrozenFrameGraph> weak     = graph;
        const auto                            lease    = Begin();
        auto                                  compiled = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        EvictFrameCaches(*device);
        graph.reset();
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        const auto ticket = std::get<EncodingTicket>(dispatched);
        EXPECT_FALSE(plan);
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->DispatchEncode(plan, pool.get())));
        auto collected = AwaitEncoding(*context, ticket);
        ASSERT_TRUE(std::holds_alternative<EncodingFailed>(collected));
        const auto &error = std::get<EncodingFailed>(collected).error;
        EXPECT_EQ(error.code, FrameErrorCode::ENCODE_FAILED);
        EXPECT_EQ(error.cause.code, GpuErrorCode::OUT_OF_MEMORY);
        EXPECT_EQ(error.cause.nativeCode, fault == Fault::NONE ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY);
        EXPECT_TRUE(weak.expired());
        EXPECT_EQ(native.pipelinesDestroyed, !device->IsDynamicRenderingEnabled() ? 7u : 2u);
        EXPECT_EQ(probe.concurrent, 0u);
        EXPECT_EQ(probe.submitCalls, 0u);
        EXPECT_EQ(probe.fenceResets, 0u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(ticket)));
        std::array<FrameCompletion, 1> completions;
        EXPECT_EQ(context->PollCompletedFrames(completions), 0u);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
        probe.fault = Fault::NONE;
        probe.endFailures.clear();
        Execute(ClearGraph());
        EXPECT_EQ(probe.submitCalls, 1u);
    }
}

TEST_P(VulkanFrameCompilerComputeFixture, WrongTicketsAndLateCancellationCannotConsumeAnotherSession)
{
    ResetContext(1, 2, 16);
    RecordingProbe probe(*device);
    Finally        cleanup{[&] {
        probe.Release();
        context.reset();
    }};
    probe.gateBegin                                = true;
    probe.holdEnd                                  = true;
    auto [graph, buffer]                           = FragmentGraph();
    std::weak_ptr<const FrozenFrameGraph> weak     = graph;
    const auto                            lease    = Begin();
    auto                                  compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket = std::get<EncodingTicket>(dispatched);
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.arrivals >= 2; }));
    }
    for (int field = 0; field < 6; ++field) {
        auto wrong = ticket;
        if (field == 0)
            wrong.frame.slot.slot = UINT32_MAX;
        if (field == 1)
            ++wrong.frame.slot.generation;
        if (field == 2)
            ++wrong.frame.slot.epoch;
        if (field == 3)
            ++wrong.frame.graphId;
        if (field == 4)
            ++wrong.frame.planId;
        if (field == 5)
            ++wrong.sessionId;
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(wrong)));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(wrong)));
    }
    EXPECT_TRUE(std::holds_alternative<FramePending>(context->TryCollectEncode(ticket)));
    probe.Release();
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.finished == 3; }));
    }
    EXPECT_FALSE(weak.expired());
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(AwaitEncoding(*context, ticket)));
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(probe.primaryBegins, 0u);
    EXPECT_EQ(probe.submitCalls, 0u);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));

    const auto next = Begin();
    EXPECT_NE(next.generation, lease.generation);
    compiled = context->CompileFrame(next, ClearGraph());
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->TryCollectEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(ticket)));
    auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(context->SubmitFrame(recorded)));
    EXPECT_EQ(probe.submitCalls, 1u);
    AwaitCompletions(1);
}

TEST_P(VulkanFrameCompilerFixture, ParallelRecordingSurvivesRejectedSubmitAndRetiresOnlyAfterCompletion)
{
    ResetContext(1, 2, 16);
    NativeProbe    native(*device);
    RecordingProbe probe(*device);
    Finally        cleanup{[&] { context.reset(); }};
    auto [graph, buffer]           = FragmentGraph();
    std::weak_ptr<const void> weak = TrackGraphGpuPayload(graph);
    const auto                lease    = Begin();
    auto                      compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    EvictFrameCaches(*device);
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket    = std::get<EncodingTicket>(dispatched);
    auto       collected = AwaitEncoding(*context, ticket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto identity = recorded->GetIdentity();
    for (const auto &[command, info] : probe.commands)
        probe.protectedPools.insert(info.pool);
    probe.fenceResetResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    auto submitted         = context->SubmitFrame(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitted));
    EXPECT_EQ(std::get<SubmissionRejected>(submitted).error.cause.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
    ASSERT_TRUE(recorded);
    EXPECT_EQ(recorded->GetIdentity(), identity);
    EXPECT_EQ(probe.submitCalls, 0u);
    probe.fenceResetResult = VK_SUCCESS;
    probe.submitResult     = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    submitted              = context->SubmitFrame(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionRejected>(submitted));
    EXPECT_EQ(std::get<SubmissionRejected>(submitted).error.cause.nativeCode, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    ASSERT_TRUE(recorded);
    EXPECT_EQ(recorded->GetIdentity(), identity);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CancelEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(lease)));
    std::array<FrameCompletion, 1> completions;
    EXPECT_EQ(context->PollCompletedFrames(completions), 0u);
    EXPECT_FALSE(weak.expired());
    EXPECT_EQ(native.pipelinesDestroyed, 0u);
    probe.submitResult = VK_SUCCESS;
    submitted          = context->SubmitFrame(recorded);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(submitted));
    EXPECT_EQ(std::get<SubmissionAccepted>(submitted).token.serial, 1u);
    EXPECT_FALSE(recorded);
    EXPECT_TRUE(std::holds_alternative<SubmissionRejected>(context->SubmitFrame(recorded)));
    probe.queryResult = VK_NOT_READY;
    EXPECT_EQ(context->PollCompletedFrames(completions), 0u);
    EXPECT_TRUE(std::holds_alternative<FrameBusy>(context->BeginFrameSlot()));
    EXPECT_FALSE(weak.expired());
    EXPECT_EQ(probe.primaryBegins, 1u);
    EXPECT_EQ(probe.arrivals, 3u);
    EXPECT_EQ(probe.submitCalls, 2u);
    probe.queryResult = VK_SUCCESS;
    AwaitCompletions(1);
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(native.pipelinesDestroyed, !device->IsDynamicRenderingEnabled() ? 7u : 2u);
    probe.protectedPools.clear();
    Execute(ClearGraph());
}

TEST_P(VulkanFrameCompilerFixture, ParallelUncertainSubmissionAndQueryFailureRetainUntilTeardown)
{
    for (bool uncertain : {false, true}) {
        ResetContext(1, 2, 16);
        NativeProbe    native(*device);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        auto [graph, buffer]           = FragmentGraph();
        std::weak_ptr<const void> weak = TrackGraphGpuPayload(graph);
        const auto                lease    = Begin();
        auto                      compiled = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        EvictFrameCaches(*device);
        graph.reset();
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded        = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        probe.submitResult   = uncertain ? VK_ERROR_UNKNOWN : VK_SUCCESS;
        const auto submitted = context->SubmitFrame(recorded);
        EXPECT_EQ(std::holds_alternative<SubmissionIndeterminate>(submitted), uncertain);
        EXPECT_EQ(std::holds_alternative<SubmissionAccepted>(submitted), !uncertain);
        EXPECT_FALSE(recorded);
        std::array<FrameCompletion, 1> completions;
        probe.queryResult = VK_NOT_READY;
        EXPECT_EQ(context->PollCompletedFrames(completions), 0u);
        EXPECT_FALSE(weak.expired());
        probe.queryResult = VK_ERROR_DEVICE_LOST;
        ASSERT_EQ(context->PollCompletedFrames(completions), 1u);
        EXPECT_EQ(completions[0].status, FrameCompletionStatus::DEVICE_LOST);
        EXPECT_EQ(context->PollCompletedFrames(completions), 0u);
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
        EXPECT_TRUE(std::holds_alternative<FrameError>(context->DiscardFrameSlot(lease)));
        EXPECT_FALSE(weak.expired());
        EXPECT_EQ(native.pipelinesDestroyed, 0u);
        probe.requireGpuWait = true;
        context.reset();
        EXPECT_TRUE(probe.idleComplete);
        EXPECT_EQ(probe.poolsDestroyed, 3u);
        EXPECT_TRUE(weak.expired());
        EXPECT_EQ(native.pipelinesDestroyed, !device->IsDynamicRenderingEnabled() ? 7u : 2u);
    }
}

TEST_P(VulkanFrameCompilerFixture, TeardownDrainsWorkersBeforeDestroyingPools)
{
    ResetContext(1, 2, 16);
    NativeProbe    native(*device);
    RecordingProbe probe(*device);
    probe.gateBegin      = true;
    probe.holdEnd        = true;
    probe.holdIdle       = true;
    probe.requireGpuWait = true;
    std::future<void> destruction;
    Finally           cleanup{[&] {
        probe.Release();
        {
            std::lock_guard lock(probe.mutex);
            probe.releaseIdle = true;
            probe.changed.notify_all();
        }
        if (destruction.valid())
            destruction.get();
        context.reset();
    }};
    auto [graph, buffer]                           = FragmentGraph();
    std::weak_ptr<const FrozenFrameGraph> weak     = graph;
    auto                                  compiled = context->CompileFrame(Begin(), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    EvictFrameCaches(*device);
    graph.reset();
    EXPECT_TRUE(std::holds_alternative<EncodingTicket>(context->DispatchEncode(plan, pool.get())));
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.arrivals >= 2; }));
    }
    std::promise<void> entered;
    auto               started = entered.get_future();
    destruction                = std::async(std::launch::async, [owned = std::move(context), &entered]() mutable {
        entered.set_value();
        owned.reset();
    });
    started.wait();
    EXPECT_EQ(destruction.wait_for(20ms), std::future_status::timeout);
    {
        std::lock_guard lock(probe.mutex);
        EXPECT_GT(probe.concurrent, 0u);
        EXPECT_EQ(probe.poolsDestroyed, 0u);
        EXPECT_FALSE(probe.idleEntered);
    }
    EXPECT_FALSE(weak.expired());
    probe.Release();
    {
        std::unique_lock lock(probe.mutex);
        ASSERT_TRUE(probe.changed.wait_for(lock, 5s, [&] { return probe.idleEntered; }));
        EXPECT_EQ(probe.concurrent, 0u);
        EXPECT_EQ(probe.poolsDestroyed, 0u);
        probe.releaseIdle = true;
        probe.changed.notify_all();
    }
    ASSERT_EQ(destruction.wait_for(5s), std::future_status::ready);
    destruction.get();
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(probe.idleComplete);
    EXPECT_EQ(probe.poolsDestroyed, 2u);
    EXPECT_EQ(native.pipelinesDestroyed, !device->IsDynamicRenderingEnabled() ? 7u : 2u);
    EXPECT_EQ(probe.primaryBegins, 0u);
    EXPECT_EQ(probe.submitCalls, 0u);
}

TEST_P(VulkanFrameCompilerFixture, AdaptiveChunkingScalesWithinTightBudgetAndLargeDrawScenes)
{
    // Tight budget=2 scales Pass 0 into 2 secondary chunks and executes small passes inline instead of failing with OOM.
    {
        ResetContext(2, 2, 2);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        auto [graph, buffer] = FragmentGraph();
        const auto req       = MakeBufferReadback(buffer, 256);
        const auto rbs       = Execute(
            graph, [](const VulkanCompiledFrame &plan) { EXPECT_EQ(plan.encodeTasks.size(), 2u); }, std::span{&req, 1});
        EXPECT_EQ(probe.primaryBegins, 1u);
        EXPECT_EQ(probe.arrivals, 2u);
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        EXPECT_EQ(pixels[0], 0u);
        EXPECT_EQ(pixels[1], 255u);
        EXPECT_EQ(pixels[4 * 4], 255u);
        EXPECT_EQ(pixels[4 * 4 + 1], 0u);
    }
    // Budget=1 executes completely inline in the primary command buffer with zero worker secondary arrivals.
    {
        ResetContext(1, 2, 1);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        auto [graph, buffer] = FragmentGraph();
        Execute(graph, [](const VulkanCompiledFrame &plan) { EXPECT_TRUE(plan.encodeTasks.empty()); });
        EXPECT_EQ(probe.primaryBegins, 1u);
        EXPECT_EQ(probe.arrivals, 0u);
    }
    // Large draw scene exceeding fixed 32-draw chunk cap scales cleanly within budget=4.
    {
        ResetContext(1, 2, 4);
        RecordingProbe probe(*device);
        Finally        cleanup{[&] { context.reset(); }};
        FrameGraphBuilder builder;
        const auto        image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
        const auto        red = ShaderOf(), green = ShaderOf(true);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
        FrameRasterPass heavy;
        heavy.color = image;
        for (uint32_t i = 0; i < 320; ++i)
            heavy.draws.push_back({i == 319 ? green : red, {}, {3, 1, 0, i}, {}});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(heavy))));
        for (uint32_t i = 0; i < 5; ++i) {
            FrameRasterPass tiny;
            tiny.color = image;
            tiny.load  = LoadOp::LOAD;
            tiny.draws.push_back({i == 4 ? red : green, {}, {3, 1, 0, 320 + i}, {{4, 0}, {4, 8}}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(tiny))));
        }
        auto       readback = Readback(builder, image);
        const auto req      = MakeBufferReadback(readback, 256);
        const auto rbs      = Execute(
            std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze()),
            [](const VulkanCompiledFrame &plan) {
                EXPECT_LE(plan.encodeTasks.size(), 4u);
                EXPECT_GE(plan.encodeTasks.size(), 2u);
            },
            std::span{&req, 1});
        EXPECT_LE(probe.arrivals, 4u);
        EXPECT_GE(probe.arrivals, 2u);
        const auto pixels = ExtractReadback(rbs);
        ASSERT_EQ(pixels.size(), 256u);
        EXPECT_EQ(pixels[0], 0u);
        EXPECT_EQ(pixels[1], 255u);
        EXPECT_EQ(pixels[4 * 4], 255u);
        EXPECT_EQ(pixels[4 * 4 + 1], 0u);
    }
}

TEST_P(VulkanFrameCompilerFixture, SmallFrameUsesInlineFastPathAndWorkerPoolsAreTransientWithWakeup)
{
    ResetContext(1, 2, 16);
    RecordingProbe probe(*device);
    Finally        cleanup{[&] {
        if (context)
            context->SetWakeupCallback({});
        context.reset();
    }};
    // Small pass executes inline on primary without spawning secondary worker tasks.
    Execute(ClearGraph(), [](const VulkanCompiledFrame &plan) { EXPECT_TRUE(plan.encodeTasks.empty()); });
    EXPECT_EQ(probe.arrivals, 0u);

    // Parallel pass lazily creates transient secondary worker pools and invokes wakeup once workers drain.
    std::vector<VkCommandPoolCreateFlags>         createdPoolFlags;
    auto                                         &fn          = const_cast<VulkanDeviceFunctions &>(device->GetDeviceFn());
    const auto                                    savedCreate = fn.vkCreateCommandPool;
    static std::vector<VkCommandPoolCreateFlags> *capturedFlags = nullptr;
    static PFN_vkCreateCommandPool                savedFn       = nullptr;
    capturedFlags                                               = &createdPoolFlags;
    savedFn                                                     = savedCreate;
    fn.vkCreateCommandPool = [](VkDevice dev, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *alloc, VkCommandPool *p) {
        capturedFlags->push_back(info->flags);
        return savedFn(dev, info, alloc, p);
    };
    Finally restorePoolCreate{[&] {
        fn.vkCreateCommandPool = savedCreate;
        capturedFlags          = nullptr;
        savedFn                = nullptr;
    }};

    std::promise<void>   woken;
    auto                 wokenFuture = woken.get_future();
    std::atomic_uint32_t wakeupCount{0};
    context->SetWakeupCallback([&]() {
        if (wakeupCount.fetch_add(1, std::memory_order_relaxed) == 0)
            woken.set_value();
    });
    auto [graph, buffer] = FragmentGraph();
    auto compiled        = context->CompileFrame(Begin(), graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = context->DispatchEncode(plan, pool.get());
    fn.vkCreateCommandPool = savedCreate;
    capturedFlags          = nullptr;
    savedFn                = nullptr;
    ASSERT_EQ(createdPoolFlags.size(), 2u);
    for (const auto flags : createdPoolFlags) {
        EXPECT_TRUE(flags & VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
        EXPECT_FALSE(flags & VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
    }
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket = std::get<EncodingTicket>(dispatched);
    ASSERT_EQ(wokenFuture.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(wakeupCount.load(), 1u);
    context->SetWakeupCallback({});
    auto collected = context->TryCollectEncode(ticket);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    AwaitCompletions(1);
}

TEST_P(VulkanFrameCompilerFixture, CompatiblePassesFuseAndMatchSplitReference)
{
    std::array<std::vector<uint8_t>, 2> pixels{};
    const bool                          renderPass = !device->IsDynamicRenderingEnabled();
    const bool                          canMerge   = renderPass || device->HasDynamicRenderingLocalRead();
    for (uint32_t split = 0; split < 2; ++split) {
        NativeProbe       probe(*device);
        FrameGraphBuilder builder;
        auto              image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
        for (uint32_t i = 0; i < 3; ++i) {
            const auto shader = ShaderOf(i == 1);
            ASSERT_TRUE(shader.IsValid());
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
            FrameRasterPass pass;
            pass.color = image;
            pass.load  = i ? LoadOp::LOAD : LoadOp::CLEAR;
            RasterDraw draw{shader, {}, {3, 1, 0, 0}, {}};
            if (i != 1)
                draw.scissor = {{i == 0 ? 0 : 4, 0}, {4, 8}};
            draw.blend.blendEn  = true;
            draw.blend.srcColor = BlendFactor::ONE;
            draw.blend.dstColor = BlendFactor::ONE;
            draw.blend.srcAlpha = BlendFactor::ONE;
            pass.draws.push_back(std::move(draw));
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
            if (split && i != 2)
                Readback(builder, image);
        }
        auto       buffer = Readback(builder, image);
        auto       graph  = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto req    = MakeBufferReadback(buffer, 256);
        const auto rbs    = Execute(
            graph,
            [&](const VulkanCompiledFrame &plan) {
                ASSERT_EQ(plan.rasterPasses.size(), 3u);
                for (uint32_t i = 0; i < 3; ++i) {
                    const auto &pass = plan.rasterPasses[i];
                    EXPECT_EQ(pass.logicalPass, split ? i * 2 : i);
                    EXPECT_EQ(pass.nativeScope, canMerge && !split ? 0 : split ? i * 2 : i);
                    if (renderPass) {
                        ASSERT_TRUE(std::holds_alternative<VulkanRenderPassInheritance>(pass.inheritance));
                        auto       info    = std::get<VulkanRenderPassInheritance>(pass.inheritance).GetInfo();
                        const auto fbIndex = split ? std::min<uint32_t>(i, 1u) : 0u;
                        ASSERT_LT(fbIndex, probe.framebuffers.size());
                        EXPECT_EQ(info.renderPass, probe.framebuffers[fbIndex].first);
                        EXPECT_EQ(info.framebuffer, probe.framebuffers[fbIndex].second);
                        EXPECT_EQ(info.subpass, split ? 0 : i);
                        EXPECT_EQ(info.subpass, probe.pipelineSubpasses[i]);
                        EXPECT_EQ(info.pNext, nullptr);
                    } else {
                        ASSERT_TRUE(std::holds_alternative<VulkanRenderingInheritance>(pass.inheritance));
                        const auto &inheritance = std::get<VulkanRenderingInheritance>(pass.inheritance);
                        auto        info        = inheritance.GetInfo();
                        EXPECT_EQ(info.colorAttachmentCount, 1u);
                        EXPECT_EQ(*info.pColorAttachmentFormats, VK_FORMAT_R8G8B8A8_UNORM);
                        EXPECT_EQ(info.rasterizationSamples, VK_SAMPLE_COUNT_1_BIT);
                        EXPECT_EQ(info.viewMask, 0u);
                        EXPECT_EQ(info.depthAttachmentFormat, VK_FORMAT_UNDEFINED);
                        EXPECT_EQ(info.stencilAttachmentFormat, VK_FORMAT_UNDEFINED);
                    }
                }
            },
            std::span{&req, 1});
        pixels[split] = ExtractReadback(rbs);
        ASSERT_EQ(pixels[split].size(), 256u);
        EXPECT_EQ(probe.renderPassBegins, renderPass ? (split ? 3u : 1u) : 0u);
        EXPECT_EQ(probe.dynamicBegins, renderPass ? 0u : (canMerge && !split ? 1u : 3u));
        EXPECT_EQ(probe.subpassTransitions, renderPass && !split ? 2u : 0u);
        EvictFrameCaches(*device);
        EXPECT_EQ(probe.pipelinesDestroyed, 3u);
        EXPECT_EQ(probe.renderPassesDestroyed, renderPass ? (split ? 2u : 1u) : 0u);
        if (renderPass)
            EXPECT_EQ(probe.subpassCounts, split ? std::vector<uint32_t>({1, 1}) : std::vector<uint32_t>({3}));
    }
    EXPECT_EQ(pixels[0], pixels[1]);
    for (size_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[0][i * 4], 255);
        EXPECT_EQ(pixels[0][i * 4 + 1], 255);
        EXPECT_EQ(pixels[0][i * 4 + 2], 0);
        EXPECT_EQ(pixels[0][i * 4 + 3], 255);
    }
}

TEST_P(VulkanFrameCompilerFixture, ClearAndAttachmentChangesSplitNativeScopes)
{
    NativeProbe       probe(*device);
    FrameGraphBuilder builder;
    auto              a = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    auto              b = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    FrameRasterPass   first;
    first.color      = a;
    first.clear      = ClearValue{1.f, 0.f, 0.f, 1.f};
    first.sideEffect = true;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(first)));
    first.clear = ClearValue{0.f, 1.f, 0.f, 1.f};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(first)));
    first.color = b;
    first.clear = ClearValue{0.f, 0.f, 1.f, 1.f};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(first)));
    const auto shader = ShaderOf();
    ASSERT_TRUE(shader.IsValid());
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
    FrameRasterPass last;
    last.color = a;
    last.load  = LoadOp::LOAD;
    last.draws.push_back({shader, {}, {3, 1, 0, 0}, {{0, 0}, {4, 8}}});
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(last))));
    auto                                 resultA = Readback(builder, a);
    auto                                 resultB = Readback(builder, b);
    auto                                 graph   = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const std::array<ReadbackRequest, 2> reqs{MakeBufferReadback(resultA, 256, 0, 1), MakeBufferReadback(resultB, 256, 0, 2)};
    const auto                           rbs = Execute(
        graph,
        [&](const VulkanCompiledFrame &plan) {
            ASSERT_EQ(plan.rasterPasses.size(), 4u);
            for (uint32_t i = 0; i < 4; ++i) {
                EXPECT_EQ(plan.rasterPasses[i].logicalPass, i);
                EXPECT_EQ(plan.rasterPasses[i].nativeScope, i);
            }
        },
        reqs);
    const bool renderPass = !device->IsDynamicRenderingEnabled();
    EXPECT_EQ(probe.renderPassBegins, renderPass ? 4u : 0u);
    EXPECT_EQ(probe.dynamicBegins, renderPass ? 0u : 4u);
    EXPECT_EQ(probe.subpassTransitions, 0u);
    for (uint32_t imageIndex = 0; imageIndex < 2; ++imageIndex) {
        const auto pixels = ExtractReadback(rbs, imageIndex + 1);
        ASSERT_EQ(pixels.size(), 256u);
        for (uint32_t i = 0; i < 64; ++i) {
            EXPECT_EQ(pixels[i * 4], imageIndex == 0 && i % 8 < 4 ? 255 : 0);
            EXPECT_EQ(pixels[i * 4 + 1], imageIndex == 0 && i % 8 >= 4 ? 255 : 0);
            EXPECT_EQ(pixels[i * 4 + 2], imageIndex == 1 ? 255 : 0);
            EXPECT_EQ(pixels[i * 4 + 3], 255);
        }
    }
}

TEST_P(VulkanFrameCompilerFixture, DiscardedStoreEndsScopeAndCannotFeedLoad)
{
    NativeProbe       probe(*device);
    FrameGraphBuilder builder;
    auto              image = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    FrameRasterPass   pass;
    pass.color = image;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
    pass.load       = LoadOp::LOAD;
    pass.store      = StoreOp::DONT_CARE;
    pass.sideEffect = true;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
    pass.load  = LoadOp::CLEAR;
    pass.store = StoreOp::STORE;
    pass.clear = ClearValue{0.f, 1.f, 0.f, 1.f};
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(pass)));
    auto       buffer = Readback(builder, image);
    auto       graph  = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    const auto req    = MakeBufferReadback(buffer, 256);
    const auto rbs    = Execute(graph, {}, std::span{&req, 1});
    if (!device->IsDynamicRenderingEnabled()) {
        EXPECT_EQ(probe.subpassCounts, std::vector<uint32_t>({2, 1}));
        EXPECT_EQ(probe.scopeStores, std::vector<VkAttachmentStoreOp>({VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE}));
    } else
        EXPECT_EQ(probe.dynamicBegins, device->HasDynamicRenderingLocalRead() ? 2u : 3u);
    const auto pixels = ExtractReadback(rbs);
    ASSERT_EQ(pixels.size(), 256u);
    for (size_t i = 0; i < 64; ++i) {
        EXPECT_EQ(pixels[i * 4], 0);
        EXPECT_EQ(pixels[i * 4 + 1], 255);
        EXPECT_EQ(pixels[i * 4 + 2], 0);
    }
    auto data                                      = graph->GetData();
    std::get<FrameRasterPass>(data.passes[2]).load = LoadOp::LOAD;
    const auto lease                               = Begin();
    auto       rejected = context->CompileFrame(lease, std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)));
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::COMPILE_FAILED);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerFixture, LocalReadRequiresDeclarationAndBackendSupport)
{
    NativeProbe       probe(*device);
    FrameGraphBuilder builder;
    auto              rtDesc = ImageOf();
    rtDesc.descriptor.usage |= ImageUsageFlagBit::INPUT_ATTACHMENT;
    rtDesc.image     = CreateBackendImage(*context, rtDesc.descriptor);
    const auto image = std::get<GraphImageHandle>(builder.Import(std::move(rtDesc)));
    {
        FrameRasterPass clearPass;
        clearPass.color = image;
        clearPass.load  = LoadOp::CLEAR;
        clearPass.store = StoreOp::STORE;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(clearPass))));
    }
    {
        FrameRasterPass localPass;
        localPass.color            = image;
        localPass.load             = LoadOp::LOAD;
        localPass.store            = StoreOp::STORE;
        localPass.inputAttachments = {RasterInputAttachment{0, image, {}}};
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(localPass))));
    }
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(image)));
    auto local    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    auto data     = local->GetData();
    auto analysis = AnalyzeFrameGraph(*local);
    ASSERT_TRUE(std::holds_alternative<FrameGraphAnalysis>(analysis));
    EXPECT_EQ(std::get<FrameGraphAnalysis>(analysis).livePasses, std::vector<uint32_t>({0, 1}));
    EXPECT_TRUE(HasColorLocalRead(std::get<FrameRasterPass>(data.passes[1])));
    const bool supportsLocalRead = device->GetCapability().supportsTileLocalRead;
    const auto lease             = Begin();
    auto       compiled          = context->CompileFrame(lease, local);
    if (supportsLocalRead) {
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
        std::get<std::unique_ptr<BackendCompiledFrame>>(compiled).reset();
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
        const auto nextLease                           = Begin();
        std::get<FrameRasterPass>(data.passes[1]).load = LoadOp::CLEAR;
        auto rejected = context->CompileFrame(nextLease, std::make_shared<const FrozenFrameGraph>(local->GetId(), std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
        EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(nextLease)));
    } else {
        ASSERT_TRUE(std::holds_alternative<FrameError>(compiled));
        EXPECT_EQ(std::get<FrameError>(compiled).code, FrameErrorCode::UNSUPPORTED);
        EXPECT_EQ(probe.pipelineAttempts, 0u);
        EXPECT_TRUE(probe.subpassCounts.empty());
        std::get<FrameRasterPass>(data.passes[1]).load = LoadOp::CLEAR;
        auto rejected = context->CompileFrame(lease, std::make_shared<const FrozenFrameGraph>(local->GetId(), std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
        EXPECT_EQ(std::get<FrameError>(rejected).code, FrameErrorCode::INVALID_ARGUMENT);
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    }
}

TEST_P(VulkanFrameCompilerFixture, LaterPipelineFailureReleasesEarlierSubpasses)
{
    NativeProbe probe(*device);
    auto        graph       = ClearGraph();
    auto        data        = graph->GetData();
    auto        pass        = std::get<FrameRasterPass>(data.passes[0]);
    const auto  greenShader = ShaderOf(true);
    ASSERT_TRUE(greenShader.IsValid());
    data.shaders.push_back(GraphShaderMetadata{greenShader, context->GetShaderReflection(greenShader)});
    pass.load            = LoadOp::LOAD;
    pass.draws[0].shader = greenShader;
    data.passes.emplace_back(pass);
    data.passes.emplace_back(pass);
    probe.pipelineFailure     = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    probe.failPipelineAttempt = 2;
    const auto lease          = Begin();
    auto       rejected       = context->CompileFrame(lease, std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)));
    ASSERT_TRUE(std::holds_alternative<FrameError>(rejected));
    EXPECT_EQ(std::get<FrameError>(rejected).cause.nativeCode, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    EvictFrameCaches(*device);
    EXPECT_EQ(probe.pipelineAttempts, 2u);
    EXPECT_EQ(probe.pipelinesDestroyed, 1u);
    EXPECT_EQ(probe.renderPassesDestroyed, !device->IsDynamicRenderingEnabled() ? 1u : 0u);
    EXPECT_EQ(probe.framebuffersDestroyed, !device->IsDynamicRenderingEnabled() ? 1u : 0u);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerComputeFixture, CompileRejectsUndefinedContentsAndUnsupportedImportsWithoutBorrowingSlot)
{
    const auto graph  = ClearGraph();
    const auto lease  = Begin();
    auto       reject = [&](FrameGraphData data, FrameErrorCode expected) {
        auto result = context->CompileFrame(lease, std::make_shared<const FrozenFrameGraph>(graph->GetId(), std::move(data)));
        ASSERT_TRUE(std::holds_alternative<FrameError>(result));
        EXPECT_EQ(std::get<FrameError>(result).code, expected);
    };
    auto data                                      = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).load = LoadOp::LOAD;
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    data                                            = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).store = StoreOp::DONT_CARE;
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    data                                = graph->GetData();
    data.images[0].descriptor.mipLevels = 2;
    reject(data, FrameErrorCode::COMPILE_FAILED);
    data.imageExports.clear();
    std::get<FrameRasterPass>(data.passes[0]).sideEffect = true;
    reject(std::move(data), FrameErrorCode::INVALID_ARGUMENT);
    data                                                    = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).colorView.mip = 1;
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    data = graph->GetData();
    ++data.images[0].descriptor.extent.width;
    reject(std::move(data), FrameErrorCode::INVALID_ARGUMENT);
    data                                                       = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).draws[0].scissor = {{7, 0}, {2, 8}};
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    data                                                               = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).draws[0].blend.writeMask = 0xFF;
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    data                                                              = graph->GetData();
    std::get<FrameRasterPass>(data.passes[0]).draws[0].blend.srcColor = BlendFactor::SRC1_COLOR;
    reject(std::move(data), FrameErrorCode::UNSUPPORTED);
    data = graph->GetData();
    data.buffers.push_back(
        {BufferOf(BufferUsageFlagBit::TRANSFER_DST), BufferUsageFlagBit::TRANSFER_DST, 256, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false});
    BufferImageCopy copy{};
    copy.subRange.layers = 1;
    copy.imageExtent     = {4, 8, 1};
    data.passes.emplace_back(BufferImageCopyPass{{graph->GetId(), 0}, {graph->GetId(), 0}, copy, ImageCopyDirection::IMAGE_TO_BUFFER});
    data.exports.push_back({{graph->GetId(), 0}, 0, 256});
    reject(std::move(data), FrameErrorCode::COMPILE_FAILED);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerComputeFixture, ForeignContextRejectsPlanAndCancellationReleasesNativeObjects)
{
    NativeProbe                           probe(*device);
    const auto                            lease  = Begin();
    auto                                  graph  = ClearGraph();
    std::weak_ptr<const FrozenFrameGraph> weak   = graph;
    auto                                  result = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    auto                            plan = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(result));
    RenderBackendInit               otherInit{};
    otherInit.inflightFrames       = 2;
    otherInit.maxRecordingsPerSlot = 2;
    auto other = CreateTestBackend(*device, otherInit);
    ASSERT_TRUE(other);
    const auto foreign = other->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<FrameError>(foreign));
    EXPECT_EQ(std::get<FrameError>(foreign).code, FrameErrorCode::WRONG_CONTEXT);
    ASSERT_TRUE(plan);
    EvictFrameCaches(*device);
    graph.reset();
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    const auto ticket = std::get<EncodingTicket>(dispatched);
    EXPECT_FALSE(weak.expired());
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket)));
    EXPECT_TRUE(weak.expired());
    EvictFrameCaches(*device);
    EXPECT_EQ(probe.pipelinesDestroyed, 1u);
    EvictFrameCaches(*device);
    EXPECT_EQ(probe.renderPassesDestroyed, !device->IsDynamicRenderingEnabled() ? 1u : 0u);
    EXPECT_TRUE(std::holds_alternative<EncodingCancelled>(context->TryCollectEncode(ticket)));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerFixture, NativeCreationFailuresCleanUpAndPreserveErrorCodes)
{
    NativeProbe probe(*device);
    auto        graph = ClearGraph();
    const auto  lease = Begin();
    if (!device->IsDynamicRenderingEnabled()) {
        probe.framebufferFailure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        auto result              = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<FrameError>(result));
        EXPECT_EQ(std::get<FrameError>(result).cause.nativeCode, VK_ERROR_OUT_OF_DEVICE_MEMORY);
        EvictFrameCaches(*device);
        EXPECT_EQ(probe.renderPassesDestroyed, 1u);
        EXPECT_EQ(probe.framebuffersDestroyed, 0u);
        probe.framebufferFailure = VK_SUCCESS;
    }
    probe.pipelineFailure = VK_ERROR_OUT_OF_HOST_MEMORY;
    auto result           = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<FrameError>(result));
    EXPECT_EQ(std::get<FrameError>(result).cause.nativeCode, VK_ERROR_OUT_OF_HOST_MEMORY);
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
    probe.pipelineFailure = VK_SUCCESS;
    const auto next       = Begin();
    result                = context->CompileFrame(next, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(result));
    std::get<std::unique_ptr<BackendCompiledFrame>>(result).reset();
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(next)));
}

TEST_P(VulkanFrameCompilerComputeFixture, DeviceLostDuringCompilationClosesContext)
{
    NativeProbe probe(*device);
    auto        graph     = ClearGraph();
    const auto  lease     = Begin();
    probe.pipelineFailure = VK_ERROR_DEVICE_LOST;
    auto result           = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<FrameError>(result));
    EXPECT_EQ(std::get<FrameError>(result).cause.code, GpuErrorCode::DEVICE_LOST);
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->CompileFrame(lease, graph)));
    EXPECT_TRUE(std::holds_alternative<FrameError>(context->BeginFrameSlot()));
    EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(lease)));
}

TEST_P(VulkanFrameCompilerFixture, SameLeaseCancelAndRetryAndRenderPassEvictionReusePso)
{
    NativeProbe probe(*device);
    ResetContext(2, 2, 16);
    auto [graph, readback] = FragmentGraph();
    const auto lease       = Begin();
    for (uint32_t retry = 0; retry < 6; ++retry) {
        auto compiled = context->CompileFrame(lease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled)) << retry;
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched)) << retry;
        const auto ticket = std::get<EncodingTicket>(dispatched);
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(context->CancelEncode(ticket))) << retry;
        auto collected = AwaitEncoding(*context, ticket);
        ASSERT_TRUE(std::holds_alternative<EncodingCancelled>(collected)) << retry;
    }
    auto compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
    AwaitCompletions(1);

    if (!device->IsDynamicRenderingEnabled()) {
        // Evicting only the RenderPass cache and recompiling must reuse the cached PSO via canonical content identity.
        probe.renderPassPipelines = 0;
        device->GetRenderPassCache().Clear();
        const auto nextLease  = Begin();
        auto       recompiled = context->CompileFrame(nextLease, graph);
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(recompiled));
        EXPECT_EQ(probe.renderPassPipelines, 0u);
        std::get<std::unique_ptr<BackendCompiledFrame>>(recompiled).reset();
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DiscardFrameSlot(nextLease)));
    }
}

TEST_P(VulkanFrameCompilerFixture, MrtMixedFormatsIndependentBlendsAndResolveSerialAndParallel)
{
    for (const uint32_t workers : {1u, 3u}) {
        SCOPED_TRACE(workers);
        ResetContext(2, workers, 8);
        const auto mrt4Shader = CompileGpuGraphicsShader(*context, kGpuMrt4Source, "VSMain", "FSMrt4");
        const auto mrt2Shader = CompileGpuGraphicsShader(*context, kGpuMrt4Source, "VSMain", "FSMrt2");
        ASSERT_TRUE(mrt4Shader.IsValid() && mrt2Shader.IsValid());

        FrameGraphBuilder builder;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, mrt4Shader)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, mrt2Shader)));
        const auto makeRt = [&](PixelFormat fmt, SampleCount samples = SampleCount::X1) {
            Image::Descriptor d;
            d.format  = fmt;
            d.extent  = {8, 8, 1};
            d.samples = samples;
            d.usage   = samples == SampleCount::X1 ? (ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC)
                                                   : ImageUsageFlags(ImageUsageFlagBit::RENDER_TARGET);
            return std::get<GraphImageHandle>(builder.CreateTransient(d));
        };
        const auto rt0 = makeRt(PixelFormat::RGBA16_SFLOAT);
        const auto rt1 = makeRt(PixelFormat::R32_SFLOAT);
        const auto rt2 = makeRt(PixelFormat::RG16_SFLOAT);
        const auto rt3 = makeRt(PixelFormat::R8_UNORM);

        FrameRasterPass mrtPass;
        mrtPass.colors = {
            RasterColorAttachment{.image = rt0, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt1, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt2, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
            RasterColorAttachment{.image = rt3, .load = LoadOp::CLEAR, .store = StoreOp::STORE, .clear = {0.f, 0.f, 0.f, 0.f}},
        };
        BlendState additiveRed{};
        additiveRed.blendEn      = true;
        additiveRed.writeMask    = 0x1;
        additiveRed.srcColor     = BlendFactor::ONE;
        additiveRed.dstColor     = BlendFactor::ONE;
        additiveRed.colorBlendOp = BlendOp::ADD;
        BlendState replace{};
        for (uint32_t i = 0; i < 40; ++i) {
            RasterDraw draw;
            draw.shader      = mrt4Shader;
            draw.command     = {3, 1, 0, i};
            draw.blendStates = {additiveRed, replace, replace, replace};
            mrtPass.draws.push_back(std::move(draw));
        }
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(mrtPass))));

        // Multi-RT 4x MSAA resolve into two resolved color targets.
        const auto      msaa0 = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X4);
        const auto      msaa1 = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X4);
        const auto      res0  = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X1);
        const auto      res1  = makeRt(PixelFormat::RGBA8_UNORM, SampleCount::X1);
        FrameRasterPass msaaPass;
        msaaPass.colors = {
            RasterColorAttachment{.image = msaa0, .load = LoadOp::CLEAR, .store = StoreOp::DONT_CARE, .resolve = RasterColorResolve{res0}},
            RasterColorAttachment{.image = msaa1, .load = LoadOp::CLEAR, .store = StoreOp::DONT_CARE, .resolve = RasterColorResolve{res1}},
        };
        msaaPass.draws.push_back({mrt2Shader, {}, {3, 1, 0, 0}, {}});
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(msaaPass))));

        const auto readOnePixel = [&](GraphImageHandle img, uint64_t bytes) {
            auto       buf = BufferOf(BufferUsageFlagBit::TRANSFER_DST, 512);
            const auto h =
                std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, buf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
            BufferImageCopy region{};
            region.imageOffset     = {2, 2, 0};
            region.imageExtent     = {1, 1, 1};
            region.subRange.layers = 1;
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(
                builder.Copy(BufferImageCopyPass{h, img, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
            EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{h, 0, bytes})));
            return buf;
        };
        auto rb0   = readOnePixel(rt0, 8);
        auto rb1   = readOnePixel(rt1, 4);
        auto rb2   = readOnePixel(rt2, 4);
        auto rb3   = readOnePixel(rt3, 1);
        auto rbMs0 = readOnePixel(res0, 4);
        auto rbMs1 = readOnePixel(res1, 4);

        const std::array<ReadbackRequest, 6> reqs{
            MakeBufferReadback(rb0, 8, 0, 1),   MakeBufferReadback(rb1, 4, 0, 2),   MakeBufferReadback(rb2, 4, 0, 3),
            MakeBufferReadback(rb3, 1, 0, 4),   MakeBufferReadback(rbMs0, 4, 0, 5), MakeBufferReadback(rbMs1, 4, 0, 6),
        };
        auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto rbs   = Execute(graph, {}, reqs);

        // Verify RT0 (RGBA16F): additive red across 40 draws = 0.80, writeMask=0x1 leaves G/B/A = 0.0.
        const auto p0 = ExtractReadback(rbs, 1);
        ASSERT_EQ(p0.size(), 8u);
        uint16_t h0[4]{};
        std::memcpy(h0, p0.data(), sizeof(h0));
        EXPECT_NEAR(HalfToFloat(h0[0]), 0.80f, 0.02f);
        EXPECT_NEAR(HalfToFloat(h0[1]), 0.0f, 0.001f);
        EXPECT_NEAR(HalfToFloat(h0[2]), 0.0f, 0.001f);
        EXPECT_NEAR(HalfToFloat(h0[3]), 0.0f, 0.001f);

        // Verify RT1 (R32F) = 0.625.
        const auto p1 = ExtractReadback(rbs, 2);
        ASSERT_EQ(p1.size(), 4u);
        float v1 = 0.f;
        std::memcpy(&v1, p1.data(), sizeof(v1));
        EXPECT_NEAR(v1, 0.625f, 1e-4f);

        // Verify RT2 (RG16F) = (0.25, 0.75).
        const auto p2 = ExtractReadback(rbs, 3);
        ASSERT_EQ(p2.size(), 4u);
        uint16_t h2[2]{};
        std::memcpy(h2, p2.data(), sizeof(h2));
        EXPECT_NEAR(HalfToFloat(h2[0]), 0.25f, 0.01f);
        EXPECT_NEAR(HalfToFloat(h2[1]), 0.75f, 0.01f);

        // Verify RT3 (R8_UNORM) ~= 128.
        const auto p3 = ExtractReadback(rbs, 4);
        ASSERT_EQ(p3.size(), 1u);
        EXPECT_NEAR(float(p3[0]), 128.f, 2.f);

        // Verify multi-RT MSAA resolves (red and green).
        const auto pm0 = ExtractReadback(rbs, 5);
        ASSERT_EQ(pm0.size(), 4u);
        EXPECT_EQ(pm0[0], 255u);
        EXPECT_EQ(pm0[1], 0u);
        EXPECT_EQ(pm0[2], 0u);
        const auto pm1 = ExtractReadback(rbs, 6);
        ASSERT_EQ(pm1.size(), 4u);
        EXPECT_EQ(pm1[0], 0u);
        EXPECT_EQ(pm1[1], 255u);
        EXPECT_EQ(pm1[2], 0u);
    }
}

TEST_P(VulkanFrameCompilerFixture, ReadOnlyDepthCoSamplingAndClearImageSerialAndParallel)
{
    for (const uint32_t workers : {1u, 3u}) {
        SCOPED_TRACE(workers);
        ResetContext(2, workers, 8);
        const auto eqShader  = CompileGpuGraphicsShader(*context, kGpuReadOnlyDepthSource, "VSMain", "PSMain");
        const auto farShader = CompileGpuGraphicsShader(*context, kGpuReadOnlyDepthSource, "VSFar", "PSMain");
        ASSERT_TRUE(eqShader.IsValid() && farShader.IsValid());
        const auto eqRefl  = context->GetShaderReflection(eqShader);
        const auto farRefl = context->GetShaderReflection(farShader);
        ASSERT_TRUE(eqRefl && farRefl);

        FrameGraphBuilder builder;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, eqShader)));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, farShader)));
        Image::Descriptor depthDesc;
        depthDesc.format    = PixelFormat::D32;
        depthDesc.extent    = {8, 8, 1};
        depthDesc.usage     = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED;
        const auto depthImg = std::get<GraphImageHandle>(builder.CreateTransient(depthDesc));

        Image::Descriptor colorDesc;
        colorDesc.format    = PixelFormat::RGBA8_UNORM;
        colorDesc.extent    = {8, 8, 1};
        colorDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::TRANSFER_SRC;
        const auto colorImg = std::get<GraphImageHandle>(builder.CreateTransient(colorDesc));
        const auto deadImg  = std::get<GraphImageHandle>(builder.CreateTransient(colorDesc));

        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = depthImg, .depth = 0.5f, .profileLabel = "test.clear.depth"})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = colorImg, .color = {0.f, 1.f, 0.f, 1.f}, .profileLabel = "test.clear.color"})));
        // Unconsumed clear must be culled cleanly.
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.ClearImage(ClearImagePass{.image = deadImg, .color = {1.f, 1.f, 0.f, 1.f}})));

        FrameRasterPass pass;
        pass.color = colorImg;
        pass.load  = LoadOp::LOAD;
        pass.depth = RasterDepthAttachment{.image = depthImg, .load = LoadOp::LOAD, .store = StoreOp::STORE, .readOnly = true};
        for (uint32_t i = 0; i < 40; ++i) {
            RasterDraw draw;
            draw.shader  = eqShader;
            draw.command = {3, 1, 0, i};
            draw.depth   = {.test = true, .write = false, .compare = CompareOp::EQUAL};
            RasterBindingDraft bindings;
            bindings.images.push_back({0, 0, depthImg, {}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(draw, *eqRefl, std::move(bindings))));
            pass.draws.push_back(std::move(draw));
        }
        // Far draw (z=0.9) fails LESS against cleared depth 0.5, proving hardware depth test is active.
        {
            RasterDraw farDraw;
            farDraw.shader  = farShader;
            farDraw.command = {3, 1, 0, 40};
            farDraw.depth   = {.test = true, .write = false, .compare = CompareOp::LESS};
            RasterBindingDraft bindings;
            bindings.images.push_back({0, 0, depthImg, {}});
            ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(SetRasterBindings(farDraw, *farRefl, std::move(bindings))));
            pass.draws.push_back(std::move(farDraw));
        }
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));

        auto       readback = BufferOf(BufferUsageFlagBit::TRANSFER_DST, 512);
        const auto rbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, readback, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        BufferImageCopy region{};
        region.imageOffset     = {2, 2, 0};
        region.imageExtent     = {1, 1, 1};
        region.subRange.layers = 1;
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(
            builder.Copy(BufferImageCopyPass{rbH, colorImg, region, ImageCopyDirection::IMAGE_TO_BUFFER})));
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{rbH, 0, 4})));

        const auto req   = MakeBufferReadback(readback, 4);
        auto       graph = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
        const auto rbs   = Execute(graph, {}, std::span{&req, 1});

        const auto px = ExtractReadback(rbs);
        ASSERT_EQ(px.size(), 4u);
        EXPECT_NEAR(float(px[0]), 128.f, 2.f);
        EXPECT_EQ(px[1], 0u);
        EXPECT_NEAR(float(px[2]), 128.f, 2.f);
        EXPECT_EQ(px[3], 255u);
    }
}

TEST_P(VulkanFrameCompilerFixture, ImageViewAndFramebufferCacheReuseAndInvalidateOnDestruction)
{
    NativeProbe probe(*device);
    auto        img    = ImageOf();
    ASSERT_TRUE(img.image.IsValid());
    const auto shader = ShaderOf();
    ASSERT_TRUE(shader.IsValid());

    const auto build = [&](const FrameGraphImage &target) {
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, shader)));
        const auto      h = std::get<GraphImageHandle>(builder.Import(target));
        FrameRasterPass pass;
        pass.color = h;
        pass.draws.push_back({shader, {}, {3, 1, 0, 0}, {}});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(h)));
        return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    };
    VulkanImage *vkImg = nullptr;
    Execute(build(img), [&](const VulkanCompiledFrame &plan) {
        ASSERT_FALSE(plan.resources.images.empty());
        vkImg = static_cast<VulkanImage *>(plan.resources.images[0].Get());
    });
    ASSERT_NE(vkImg, nullptr);
    const size_t viewsAfterFirst = vkImg->GetCachedViewCount();
    const size_t fbAfterFirst    = probe.framebuffers.size();
    Execute(build(img));
    // Second frame reuses both cached image views and cached framebuffer.
    EXPECT_EQ(vkImg->GetCachedViewCount(), viewsAfterFirst);
    EXPECT_EQ(probe.framebuffers.size(), fbAfterFirst);
    if (!device->IsDynamicRenderingEnabled()) {
        EXPECT_EQ(fbAfterFirst, 1u);
        const uint32_t destroyedBefore = probe.framebuffersDestroyed;
        // Destroying the image must synchronously invalidate and destroy its cached VkFramebuffer.
        vkImg = nullptr;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(context->DestroyImage(img.image)));
        EXPECT_GT(probe.framebuffersDestroyed, destroyedBefore);
        // Subsequent frame with a replacement image compiles and runs cleanly with validation active.
        auto replacement = ImageOf();
        Execute(build(replacement));
    }
}

TEST_P(VulkanFrameCompilerFixture, MultiPassModerateDrawsActivateParallelEncodingAndTelemetry)
{
    ResetContext(2, 3, 8);
    const auto red   = ShaderOf(false);
    const auto green = ShaderOf(true);
    ASSERT_TRUE(red.IsValid() && green.IsValid());
    FrameGraphBuilder builder;
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, red)));
    ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, green)));
    const auto target = std::get<GraphImageHandle>(builder.Import(ImageOf()));
    for (uint32_t passIdx = 0; passIdx < 4; ++passIdx) {
        FrameRasterPass pass;
        pass.color        = target;
        pass.load         = passIdx == 0 ? LoadOp::CLEAR : LoadOp::LOAD;
        pass.profileLabel = "test.parallel.pass." + std::to_string(passIdx);
        for (uint32_t d = 0; d < 20; ++d) {
            const bool isLast = (passIdx == 3 && d == 19);
            pass.draws.push_back({isLast ? green : red, {}, {3, 1, 0, passIdx * 20 + d}, {}});
        }
        ASSERT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(pass))));
    }
    auto readback = Readback(builder, target);
    auto graph    = std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());

    const auto lease    = Begin();
    auto       compiled = context->CompileFrame(lease, graph);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
    auto dispatched = context->DispatchEncode(plan, pool.get());
    ASSERT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
    auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
    auto       recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
    const auto req      = MakeBufferReadback(readback, 256);
    ASSERT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded, {}, std::span{&req, 1})));

    const auto pollOne = [&]() -> FrameCompletion {
        std::array<FrameCompletion, 1> completed;
        const auto                     start    = std::chrono::steady_clock::now();
        const auto                     deadline = start + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (context->PollCompletedFrames(completed))
                return completed[0];
            gputest::PollWait(start);
        }
        ADD_FAILURE() << "Completion timed out";
        return {};
    };
    const auto done = pollOne();
    ASSERT_EQ(done.status, FrameCompletionStatus::COMPLETE);
    const auto &t = done.telemetry;
    EXPECT_EQ(t.rasterPasses, 4u);
    EXPECT_EQ(t.drawCalls, 80u);
    EXPECT_GE(t.encodeTasks, 2u);
    EXPECT_FALSE(t.encodeSerialFallback);

    const auto px = ExtractReadback(context->ConsumeCompletedReadbacks());
    ASSERT_EQ(px.size(), 256u);
    EXPECT_EQ(px[0], 0u);
    EXPECT_EQ(px[1], 255u);
    EXPECT_EQ(px[2], 0u);
    EXPECT_EQ(px[3], 255u);
}

TEST_P(VulkanFrameCompilerFixture, DynamicGpuProfilingToggleAndAllPassTypesTelemetry)
{
    ResetContext(2, 2, 8, /*gpuProfiling=*/false);
    EXPECT_FALSE(context->IsGpuProfilingEnabled());

    const auto computeShader = ComputeShaderOf();
    const auto drawShader    = ShaderOf(true);
    ASSERT_TRUE(computeShader.IsValid() && drawShader.IsValid());

    class NoOpCustomEncoder final : public FrameCustomPassEncoder {
    public:
        FrameOperationResult Encode(FrameCustomPassContext &) const noexcept override
        {
            return FrameOperationComplete{};
        }
    };

    const auto buildAllPasses = [&]() {
        FrameGraphBuilder builder;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, computeShader)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(RegisterGraphShader(builder, *context, drawShader)));
        auto       dstBuf = StorageBufferOf();
        auto       bufRb  = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
        auto       rbBuf  = BufferOf(BufferUsageFlagBit::TRANSFER_DST);
        const auto storH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, dstBuf, CopyBufferState::COMMON, CopyBufferState::COMMON, false));
        const auto bufRbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, bufRb, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto rbH =
            std::get<GraphBufferHandle>(ImportBackendBuffer(builder, *context, rbBuf, CopyBufferState::HOST_READ, CopyBufferState::HOST_READ, false));
        const auto imgH = std::get<GraphImageHandle>(builder.Import(ImageOf()));

        // 1. ClearImage
        ClearImagePass clearPass;
        clearPass.image        = imgH;
        clearPass.color        = ClearValue{0.f, 0.f, 1.f, 1.f};
        clearPass.profileLabel = "prof.clear";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.ClearImage(clearPass)));

        // 2. Compute
        FrameComputePass comp;
        comp.shader       = computeShader;
        comp.dispatch     = CmdDispatch{4, 1, 1};
        comp.profileLabel = "prof.compute";
        ComputeBindingDraft cb;
        cb.buffers.push_back({0, 0, {storH, 0, 64}, 0, FrameAccessMode::WRITE});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(SetComputeBindings(comp, std::move(cb))));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Compute(std::move(comp))));

        // 3. BufferCopy (copies compute output to host-readback buffer so both passes stay live)
        BufferCopyPass bufCopy{storH, bufRbH, 0, 0, 64};
        bufCopy.profileLabel = "prof.bufcopy";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(bufCopy)));

        // 4. Raster
        FrameRasterPass raster;
        raster.color        = imgH;
        raster.load         = LoadOp::LOAD;
        raster.profileLabel = "prof.raster";
        raster.draws.push_back({drawShader, {}, {3, 1, 0, 0}, {}});
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Raster(std::move(raster))));

        // 5. Custom
        FrameCustomPass custom;
        custom.name         = "custom.noop";
        custom.profileLabel = "prof.custom";
        custom.encoder      = std::make_shared<NoOpCustomEncoder>();
        custom.sideEffect   = true;
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Custom(std::move(custom))));

        // 6. BufferImageCopy
        BufferImageCopy region{};
        region.subRange.layers = 1;
        region.imageExtent     = {8, 8, 1};
        BufferImageCopyPass imgCopy{rbH, imgH, region, ImageCopyDirection::IMAGE_TO_BUFFER};
        imgCopy.profileLabel = "prof.imgcopy";
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Copy(imgCopy)));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{bufRbH, 0, 64})));
        EXPECT_TRUE(std::holds_alternative<FrameOperationComplete>(builder.Export(GraphBufferExport{rbH, 0, 256})));
        return std::get<std::shared_ptr<const FrozenFrameGraph>>(builder.Freeze());
    };

    const auto run = [&](const std::shared_ptr<const FrozenFrameGraph> &graph) -> FrameCompletion {
        const auto lease    = Begin();
        auto       compiled = context->CompileFrame(lease, graph);
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
            << (std::holds_alternative<FrameError>(compiled) ? std::get<FrameError>(compiled).message : "no-work");
        if (!std::holds_alternative<std::unique_ptr<BackendCompiledFrame>>(compiled))
            return {};
        auto plan       = std::move(std::get<std::unique_ptr<BackendCompiledFrame>>(compiled));
        auto dispatched = context->DispatchEncode(plan, pool.get());
        EXPECT_TRUE(std::holds_alternative<EncodingTicket>(dispatched));
        auto collected = AwaitEncoding(*context, std::get<EncodingTicket>(dispatched));
        EXPECT_TRUE(std::holds_alternative<std::unique_ptr<RecordedFrame>>(collected));
        auto recorded = std::move(std::get<std::unique_ptr<RecordedFrame>>(collected));
        EXPECT_TRUE(std::holds_alternative<SubmissionAccepted>(context->SubmitFrame(recorded)));
        std::array<FrameCompletion, 1> completed;
        const auto                     start    = std::chrono::steady_clock::now();
        const auto                     deadline = start + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (context->PollCompletedFrames(completed))
                return completed[0];
            gputest::PollWait(start);
        }
        ADD_FAILURE() << "Completion timed out";
        return {};
    };

    // Frame 1: profiling OFF.
    const auto off1 = run(buildAllPasses());
    ASSERT_EQ(off1.status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(off1.gpuProfile));

    // Toggle ON at runtime without recreating backend.
    ASSERT_TRUE(context->SetGpuProfilingEnabled(true));
    EXPECT_TRUE(context->IsGpuProfilingEnabled());
    const auto on = run(buildAllPasses());
    ASSERT_EQ(on.status, FrameCompletionStatus::COMPLETE);
    const auto *profile = std::get_if<FrameGpuProfile>(&on.gpuProfile);
    ASSERT_NE(profile, nullptr);
    EXPECT_TRUE(std::isfinite(profile->totalMilliseconds));
    EXPECT_GE(profile->totalMilliseconds, 0.0);
    for (const char *expectedLabel : {"prof.clear", "prof.bufcopy", "prof.compute", "prof.raster", "prof.custom", "prof.imgcopy"}) {
        const auto found = std::ranges::find_if(profile->intervals, [&](const auto &i) { return i.label == expectedLabel; });
        ASSERT_NE(found, profile->intervals.end()) << "Missing GPU interval: " << expectedLabel;
        EXPECT_TRUE(std::isfinite(found->milliseconds));
        EXPECT_GE(found->milliseconds, 0.0);
    }
    EXPECT_EQ(on.telemetry.rasterPasses, 1u);
    EXPECT_EQ(on.telemetry.computePasses, 1u);
    EXPECT_EQ(on.telemetry.copyPasses, 2u);
    EXPECT_EQ(on.telemetry.clearPasses, 1u);
    EXPECT_EQ(on.telemetry.customPasses, 1u);
    EXPECT_GT(on.telemetry.barriers, 0u);
    EXPECT_GT(on.telemetry.psoHits + on.telemetry.psoMisses, 0u);

    // Toggle OFF at runtime cleanly.
    ASSERT_TRUE(context->SetGpuProfilingEnabled(false));
    EXPECT_FALSE(context->IsGpuProfilingEnabled());
    const auto off2 = run(buildAllPasses());
    ASSERT_EQ(off2.status, FrameCompletionStatus::COMPLETE);
    EXPECT_TRUE(std::holds_alternative<std::monostate>(off2.gpuProfile));
}

INSTANTIATE_TEST_SUITE_P(VulkanModes, VulkanFrameCompilerFixture, testing::Values(TestVulkanMode::DYNAMIC_RENDERING, TestVulkanMode::RENDER_PASS));
INSTANTIATE_TEST_SUITE_P(VulkanCompute, VulkanFrameCompilerComputeFixture, testing::Values(TestVulkanMode::DYNAMIC_RENDERING));
