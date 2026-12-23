#pragma once

#include "OpaquePass.h"
#include "SceneMaterialBindings.h"
#include "SceneTsaaRenderer.h"
#include "TransparentPass.h"
#include <aurora/renderer/IRenderFeature.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sky::aurora {

    // Shared per-frame draw binding caches and Set 0-3 hoisting helpers used across pipeline stages.
    class DrawBindingContext {
    public:
        struct HoistedMaterialSet {
            const Shader        *shader = nullptr;
            RenderResourceKey    materialResource;
            FrameBindingGroupUse set2;
        };

        struct PerDrawSet3Plan {
            const Shader                            *shader       = nullptr;
            bool                                     canFastPath  = false;
            bool                                     hasBatch     = false;
            bool                                     hasSurface   = false;
            bool                                     hasSkinning  = false;
            bool                                     hasInstances = false;
            ShaderResourceType                       batchType    = ShaderResourceType::UNIFORM_BUFFER;
            ShaderResourceType                       surfaceType  = ShaderResourceType::UNIFORM_BUFFER;
            std::shared_ptr<const UniformUploadPlan> batchPlan;
            std::shared_ptr<const UniformUploadPlan> surfacePlan;
        };

        struct CachedShadowCasterSets {
            bool                 ready = false;
            FrameBindingGroupUse set2;
            FrameBindingGroupUse set3;
        };

        void BeginView(DeviceFrameLease lease, uint64_t graphId);
        void ClearPerFrameCaches();
        void Reset();

        SceneTsaaRenderer::SkinningUploadCache &SkinningCache() noexcept
        {
            return skinningCache;
        }
        SceneTsaaRenderer::InstanceUploadCache &InstanceCache() noexcept
        {
            return instanceCache;
        }
        SceneMaterialReflectionCache &MaterialSchemaCache() noexcept
        {
            return materialSchemaCache;
        }

        static bool ShaderDeclaresSlot(const Shader &shader, uint32_t set, uint32_t binding) noexcept;
        static bool AnyDrawUsesSlot(std::span<const ResolvedRasterDraw> draws, uint32_t set, uint32_t binding) noexcept;
        static void OrientDepthForReverseZ(std::vector<RasterDraw> &draws, bool reverseDepth) noexcept;

        FrameOperationResult BindGlobal(FrameGraphBuildContext &context, PassResourceBindings &bindings, bool needsPointSampler);

        FrameOperationResult BindOpaqueDraws(FrameGraphBuildContext         &context,
                                             const shared::OpaquePassParams &params,
                                             std::span<ResolvedRasterDraw>   draws,
                                             const PassResourceBindings     &lighting,
                                             const PassResourceBindings     &environment,
                                             const PassResourceBindings     &gi,
                                             std::vector<RasterDraw>        &boundDraws);

        FrameOperationResult BindTransparentDraws(FrameGraphBuildContext              &context,
                                                  const shared::TransparentPassParams &transparentParams,
                                                  const shared::OpaquePassParams      &opaqueParams,
                                                  std::span<ResolvedRasterDraw>        draws,
                                                  GraphImageHandle                     sceneColor,
                                                  GraphImageHandle                     sceneDepth,
                                                  const SamplerPtr                    &colorSampler,
                                                  const PassResourceBindings          &lighting,
                                                  const PassResourceBindings          &environment,
                                                  const PassResourceBindings          &gi,
                                                  std::vector<RasterDraw>             &boundDraws);

        FrameOperationResult BindShadowDraws(FrameGraphBuildContext             &context,
                                             std::span<const ResolvedRasterDraw> casters,
                                             const Matrix4                      &projection,
                                             bool                                enableDepthPancaking,
                                             std::vector<RasterDraw>            &draws);

        FrameOperationResult BindShadowDraws(FrameGraphBuildContext              &context,
                                             std::span<const ResolvedRasterDraw>  baseCasters,
                                             std::span<const uint32_t>            casterIndices,
                                             const Matrix4                       &projection,
                                             bool                                 enableDepthPancaking,
                                             std::vector<HoistedMaterialSet>     &hoistedMaterials,
                                             std::vector<PerDrawSet3Plan>        &set3Plans,
                                             std::vector<CachedShadowCasterSets> &cachedCasterSets,
                                             std::vector<std::byte>              &encodeScratch,
                                             std::vector<RasterDraw>             &draws);

    private:
        DeviceFrameLease                       cacheLease{};
        uint64_t                               cacheGraph = 0;
        SceneTsaaRenderer::SkinningUploadCache skinningCache;
        SceneTsaaRenderer::InstanceUploadCache instanceCache;
        SceneMaterialReflectionCache           materialSchemaCache;
        SamplerPtr                             pointClampSampler;
    };

} // namespace sky::aurora
