#pragma once

#include "OpaquePass.h"
#include "TransparentPass.h"
#include <aurora/pipeline/MaterialBindingCache.h>
#include <aurora/pipeline/SceneBlackboard.h>
#include <aurora/pipeline/SceneDynamicBatchUploader.h>
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace sky::aurora {

    struct ViewObjectMotionInfo {
        Matrix4                                   prevWorld = RenderIdentityMatrix();
        std::shared_ptr<const RenderSkinningData> prevSkin;
        std::shared_ptr<const RenderInstanceData> prevInstances;
        bool                                      valid = false;
    };

    // Shared draw resolution, cross-frame Set-2 MaterialBindingCache, and single-upload Set-3 batch binding context.
    class DrawBindingContext {
    public:
        using MotionLookupFn = std::function<ViewObjectMotionInfo(const PreparedObjectData &,
                                                                  const std::shared_ptr<const RenderSkinningData> &,
                                                                  const std::shared_ptr<const RenderInstanceData> &)>;

        void BeginView(BackendFrameSlot slot, uint64_t graphId, uint32_t deviceEpoch);
        void ClearPerFrameCaches();
        void Reset();

        MaterialBindingCache &Materials() noexcept
        {
            return materialCache;
        }
        const MaterialBindingCache &Materials() const noexcept
        {
            return materialCache;
        }
        SceneDynamicBatchUploader &BatchUploader() noexcept
        {
            return batchUploader;
        }
        const SceneDynamicBatchUploadResult &ViewBatchUpload() const noexcept
        {
            return viewBatchUpload;
        }
        bool HasViewBatch() const noexcept
        {
            return viewBatchFlushed;
        }
        uint32_t GetObjectAuxOffset(uint32_t objectIndex) const noexcept
        {
            return objectIndex < viewObjectAuxOffsets.size() ? viewObjectAuxOffsets[objectIndex] : 0u;
        }
        bool GetObjectMotionValid(uint32_t objectIndex) const noexcept
        {
            return objectIndex < viewObjectMotionValid.size() && viewObjectMotionValid[objectIndex] != 0u;
        }

        // Uploads gSceneObjects[] plus deduplicated skinning/instance buffers once for all passes in the current view.
        FrameOperationResult PrepareViewBatch(FrameGraphBuildContext &context, const PreparedViewData &view, MotionLookupFn motionLookup = {});
        void                 SyncDrawAuxOffsets(std::span<PipelineSceneDraw> draws) const noexcept;

        std::variant<FrameError, FrameBindingGroupUse> GetOrBuildSet3Group(FrameGraphBuildContext &context, ShaderHandle shader);

        std::variant<FrameError, std::vector<PipelineSceneDraw>> ResolveDraws(FrameGraphBuildContext &context,
                                                                              const PreparedViewData &view,
                                                                              PreparedDrawList        list,
                                                                              Name                    tag,
                                                                              Rect2D                  scissor,
                                                                              const ShaderVariant    *pipelineValues = nullptr);

        static RasterDraw MakeBaseRasterDraw(const PipelineSceneDraw &src);
        static void FillDrawPushConstants(RasterDraw &draw, const ShaderReflection &reflection, const SceneDrawPushConstants &push) noexcept;
        static bool ShaderDeclaresSlot(const FrameGraphBuildContext &context, ShaderHandle shader, uint32_t set, uint32_t binding) noexcept;
        static bool AnyDrawUsesSlot(const FrameGraphBuildContext      &context,
                                    std::span<const PipelineSceneDraw> draws,
                                    uint32_t                           set,
                                    uint32_t                           binding) noexcept;
        static void OrientDepthForReverseZ(std::vector<RasterDraw> &draws, bool reverseDepth) noexcept;

        FrameOperationResult BindGlobal(FrameGraphBuildContext &context, PassResourceBindings &bindings, bool needsPointSampler);

        FrameOperationResult BindOpaqueDraws(FrameGraphBuildContext            &context,
                                             const shared::OpaquePassParams    &params,
                                             std::span<const PipelineSceneDraw> draws,
                                             const PassResourceBindings        &lighting,
                                             const PassResourceBindings        &environment,
                                             const PassResourceBindings        &gi,
                                             std::vector<RasterDraw>           &boundDraws);

        FrameOperationResult BindTransparentDraws(FrameGraphBuildContext              &context,
                                                  const shared::TransparentPassParams &transparentParams,
                                                  std::span<const PipelineSceneDraw>   draws,
                                                  GraphImageHandle                     sceneColor,
                                                  GraphImageHandle                     sceneDepth,
                                                  SamplerHandle                        colorSampler,
                                                  const PassResourceBindings          &lighting,
                                                  const PassResourceBindings          &environment,
                                                  const PassResourceBindings          &gi,
                                                  std::vector<RasterDraw>             &boundDraws);

        FrameOperationResult BindShadowDraws(FrameGraphBuildContext            &context,
                                             std::span<const PipelineSceneDraw> casters,
                                             const Matrix4                     &projection,
                                             bool                               enableDepthPancaking,
                                             std::vector<RasterDraw>           &draws);

        FrameOperationResult BindShadowDraws(FrameGraphBuildContext            &context,
                                             std::span<const PipelineSceneDraw> baseCasters,
                                             std::span<const uint32_t>          casterIndices,
                                             const Matrix4                     &projection,
                                             bool                               enableDepthPancaking,
                                             std::vector<RasterDraw>           &draws);

    private:
        FrameOperationResult ValidatePerDrawAuxContracts(const FrameGraphBuildContext &context,
                                                         ShaderHandle                  shader,
                                                         const PipelineSceneDraw      &src) const;

        BackendFrameSlot                                    cacheSlot{};
        uint64_t                                            cacheGraph       = 0;
        uint32_t                                            cacheDeviceEpoch = 0;
        MaterialBindingCache                                materialCache;
        SceneDynamicBatchUploader                           batchUploader;
        SceneDynamicBatchUploadResult                       viewBatchUpload;
        bool                                                viewBatchFlushed = false;
        std::vector<uint32_t>                               viewObjectAuxOffsets;
        std::vector<uint8_t>                                viewObjectMotionValid;
        std::vector<std::pair<ShaderHandle, FrameBindingGroupUse>> viewSet3Groups;
        SamplerHandle                                       pointClampSampler;
    };

} // namespace sky::aurora
