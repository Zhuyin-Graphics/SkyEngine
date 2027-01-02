#pragma once

#include <array>
#include <aurora/pipeline/SceneDecal.h>
#include <aurora/pipeline/SceneHighlight.h>
#include <aurora/pipeline/SceneOcclusionCuller.h>
#include <aurora/pipeline/ScenePostProcess.h>
#include <aurora/pipeline/SceneRenderFeature.h>
#include <aurora/renderer/IRenderStageContributor.h>
#include <aurora/renderer/SceneMedium.h>
#include <memory>
#include <optional>
#include <vector>

namespace sky::aurora {

    struct PipelineSceneDraw {
        PreparedDrawItem                          item;
        RenderEntityRef                           entity;
        Matrix4                                   world = RenderIdentityMatrix();
        std::optional<AABB>                       worldBounds;
        RenderResourceKey                         meshResource;
        RenderResourceKey                         materialResource;
        uint64_t                                  temporalReset = 0;
        std::shared_ptr<const RenderSkinningData> skinning;
        std::shared_ptr<const RenderInstanceData> instances;
        ResolvedMaterialBinding                   material;
        ResolvedMeshDraw                          mesh;
        FrameBindingGroupUse                      set2Group;
        Rect2D                                    scissor;
        uint32_t                                  instanceCount    = 1u;
        uint32_t                                  sceneObjectIndex = UINT32_MAX;
        uint32_t                                  auxOffset        = 0u;
    };

    // Per-view transient blackboard owned by SceneRenderPipeline during a single BuildView pass.
    struct SceneBlackboard {
        FrameRenderTarget  target{};
        Extent2D           extent{};
        PixelFormat        hdrFormat = PixelFormat::RGBA16_SFLOAT;
        bool               hdr       = false;
        SceneFrameExposure frameExposure{};
        bool               sceneMediumPassActive          = false;
        bool               reverseDepth                   = false;
        bool               tsaaActive                     = false;
        bool               tbdrSkipDepthPrepass           = false;
        bool               dynamicSky                     = false;
        bool               unknownTemporalResponse        = false;
        bool               stableDepthBuilt               = false;
        bool               transparentUsesSceneColor      = false;
        bool               transparentUsesSceneDepth      = false;
        bool               transparentUsesDepthAttachment = false;
        bool               transparentWritesDepth         = false;

        Matrix4 sceneToLogical         = RenderIdentityMatrix();
        Matrix4 stableProjection       = RenderIdentityMatrix();
        Matrix4 jitteredProjection     = RenderIdentityMatrix();
        Matrix4 stableViewProjection   = RenderIdentityMatrix();
        Matrix4 jitteredViewProjection = RenderIdentityMatrix();
        Vector4 cameraPosition{0.f, 0.f, 0.f, 1.f};

        GraphImageHandle       color{};
        GraphImageHandle       sceneDepth{};
        GraphImageHandle       stableDepth{};
        GraphImageHandle       motionVectors{};
        GraphImageHandle       reactiveMask{};
        GraphImageHandle       sceneColorCopy{};
        GraphImageHandle       shadowAtlas{};
        uint32_t               shadowResolution   = 0;
        uint32_t               shadowCascadeCount = 0;
        std::array<Matrix4, 4> shadowCascadeProjections{};
        HiZPyramidResult       hiZ{};

        std::optional<SceneHeightFog> medium;
        SceneMediumLightingResources  mediumLighting{};
        SceneMediumRenderQuality      mediumQuality{};
        ScenePrimaryDirectionalLight  primaryLight{};
        SceneViewSettings             viewSettings{};
        SceneEnvironmentInputs        environmentImages{};
        ScenePostProcessSettings      postSettings{};
        std::vector<SceneDecalDesc>   decals;
        SceneHighlightStyle           highlightStyle{};

        std::vector<PipelineSceneDraw> opaqueDraws;
        std::vector<PipelineSceneDraw> transparentDraws;
        std::vector<PipelineSceneDraw> selectedDraws;

        template <class T>
        void SetSlot(SceneExtensionTypeId typeId, std::shared_ptr<T> value)
        {
            stageSlots.Set(typeId, std::move(value));
        }

        template <class T>
        std::shared_ptr<const T> GetSlot(SceneExtensionTypeId typeId) const noexcept
        {
            return stageSlots.Get<T>(typeId);
        }

        SceneStageViewContext MakeStageViewContext(const PreparedViewData &view) noexcept
        {
            return SceneStageViewContext{
                .view                   = view,
                .color                  = color,
                .depth                  = sceneDepth,
                .stableDepth            = stableDepth.graph != 0 ? stableDepth : sceneDepth,
                .temporalResponse       = reactiveMask,
                .hiZ                    = hiZ.image,
                .extent                 = extent,
                .hiZExtent              = hiZ.extent,
                .hiZMipCount            = hiZ.mipCount,
                .sceneToLogical         = sceneToLogical,
                .logicalToClip          = target.logicalToClip,
                .jitteredViewProjection = jitteredViewProjection,
                .stableViewProjection   = stableViewProjection,
                .reverseDepth           = reverseDepth,
                .tsaaActive             = tsaaActive,
                .tbdrSkipDepthPrepass   = tbdrSkipDepthPrepass,
                .preExposure            = frameExposure.preExposure,
                .invPreExposure         = frameExposure.invPreExposure,
                .sceneMediumPassActive  = sceneMediumPassActive,
                .medium                 = {.medium = medium ? &*medium : nullptr, .lighting = mediumLighting, .quality = mediumQuality},
                .shadow                 = {.atlas              = shadowAtlas,
                                           .resolution         = shadowResolution,
                                           .cascadeCount       = shadowCascadeCount,
                                           .cascadeProjections = shadowCascadeProjections},
                .primaryLight           = primaryLight,
                .slots                  = &stageSlots,
            };
        }

        SceneStageSlotTable stageSlots;
    };

} // namespace sky::aurora
