#include "stages/ShadowAndLightingStage.h"

#include "SceneLightingPass.h"
#include "SceneShadow.h"

namespace sky::aurora {

    FrameOperationResult ShadowAndLightingStage::Prepare(FrameFeaturePrepareContext &context,
                                                         const ShaderResources      &shaders,
                                                         bool                        physicalSky,
                                                         bool                        authoredSpecular,
                                                         bool                        physicalMedium,
                                                         bool                        physicalCloud)
    {
        return environmentRenderer.Prepare(context, shaders, physicalSky, authoredSpecular, physicalMedium, physicalCloud);
    }

    FrameOperationResult ShadowAndLightingStage::BuildLightingResources(FrameGraphBuildContext &context, SceneBlackboard &blackboard)
    {
        const auto lightingResources = environmentRenderer.BuildLightingResources(context, blackboard.medium);
        if (const auto *error = std::get_if<FrameError>(&lightingResources)) {
            return *error;
        }
        blackboard.mediumLighting = std::get<SceneMediumLightingResources>(lightingResources);
        blackboard.mediumQuality  = environmentRenderer.GetQuality().medium;
        if (blackboard.viewSettings.referenceMedium != 0u) {
            blackboard.mediumQuality.resolutionDivisor = 1u;
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult ShadowAndLightingStage::BuildLightingAndShadows(FrameGraphBuildContext &context,
                                                                         const PreparedViewData &view,
                                                                         SceneBlackboard        &blackboard,
                                                                         DrawBindingContext     &drawBindings,
                                                                         const ShaderVariant    &pipelineValues,
                                                                         PassResourceBindings   &lightingBindings,
                                                                         PassResourceBindings   &environmentBindings,
                                                                         bool                    hasExternalShadowCasters)
    {
        shared::SceneLightingParams params{};
        params.shadowViewProjection0    = RenderIdentityMatrix();
        params.shadowViewProjection1    = RenderIdentityMatrix();
        params.shadowViewProjection2    = RenderIdentityMatrix();
        params.shadowViewProjection3    = RenderIdentityMatrix();
        params.shadowCascadeSplits      = {25.f, 80.f, 250.f, 600.f};
        params.shadowCascadeTexelSizes  = {0.05f, 0.15f, 0.4f, 1.0f};
        params.shadowCascadeDepthRanges = {50.f, 100.f, 200.f, 400.f};
        params.shadowControl            = {0.f, 0.5f, -1.f, 1.5f};
        params.shadowParams             = {1.5f, 0.10f, 0.15f, 4.f};
        params.shadowCameraForward      = {0.f, 0.f, -1.f, 600.f};

        const ClusteredLightGridConfig clusterConfig = DeriveClusteredLightGridConfig(view.view);
        std::string                    clusterError;
        if (!BuildLightClusters(view, clusterConfig, clusterBuffers, params, clusterError, &clusterScratch, &blackboard.stableViewProjection,
                                hasExternalShadowCasters)) {
            return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = std::move(clusterError)};
        }

        std::optional<ShadowCascadePlan> shadowPlan;
        if (clusterBuffers.shadowLightIndex != 0) {
            const auto cascades = BuildDirectionalShadowCascades(view, clusterBuffers.shadowLight, hasExternalShadowCasters);
            if (const auto *error = std::get_if<FrameError>(&cascades)) {
                return *error;
            }
            shadowPlan                      = std::get<ShadowCascadePlan>(cascades);
            const auto &csm                 = *shadowPlan;
            params.shadowControl            = {static_cast<float>(clusterBuffers.shadowLightIndex), csm.depthBiasTexels, -1.f, csm.normalBiasTexels};
            params.shadowParams             = {csm.slopeBiasScale, csm.transitionFraction, csm.fadeFraction, static_cast<float>(csm.cascadeCount)};
            params.shadowCameraForward      = {csm.cameraForward.x, csm.cameraForward.y, csm.cameraForward.z, csm.maxShadowDistance};
            params.shadowCascadeSplits      = csm.splits;
            params.shadowCascadeTexelSizes  = csm.texelSizes;
            params.shadowCascadeDepthRanges = csm.depthRanges;
            params.shadowViewProjection0    = csm.cascades[0].projection;
            params.shadowViewProjection1    = csm.cascades[1].projection;
            params.shadowViewProjection2    = csm.cascades[2].projection;
            params.shadowViewProjection3    = csm.cascades[3].projection;
        }

        constexpr uint32_t kCascadeCount = ShadowCascadePlan::MAX_CASCADES;
        const uint32_t     resolution    = shadowPlan ? shadowPlan->resolution : 1u;
        Image::Descriptor  desc;
        desc.format      = PixelFormat::D32;
        desc.extent      = {.width = resolution, .height = resolution, .depth = 1};
        desc.arrayLayers = kCascadeCount;
        desc.usage       = ImageUsageFlagBit::DEPTH_STENCIL | ImageUsageFlagBit::SAMPLED;
        const auto image = context.CreateImage(desc);
        if (const auto *error = std::get_if<FrameError>(&image)) {
            return *error;
        }
        const auto shadowHandle = std::get<GraphImageHandle>(image);
        blackboard.shadowAtlas  = shadowHandle;
        blackboard.shadowResolution = resolution;
        blackboard.shadowCascadeCount = shadowPlan ? shadowPlan->cascadeCount : 0u;
        if (shadowPlan) {
            for (uint32_t c = 0; c < kCascadeCount; ++c) {
                blackboard.shadowCascadeProjections[c] = shadowPlan->cascades[c].projection;
            }
        }

        const auto clearCascade = [&](uint32_t layer) -> FrameOperationResult {
            ClearImagePass clear;
            clear.image        = shadowHandle;
            clear.range        = {0, 1, layer, 1};
            clear.depth        = 1.f;
            clear.profileLabel = "scene.shadow.clear";
            return context.ClearImage(std::move(clear));
        };

        if (shadowPlan) {
            auto resolved = context.ResolveDraws(Name("shadow"), {.offset = {.x = 0, .y = 0}, .extent = {.width = resolution, .height = resolution}},
                                                 PreparedDrawList::SHADOW_CASTERS, &pipelineValues);
            if (const auto *error = std::get_if<FrameError>(&resolved)) {
                return *error;
            }
            const auto                                          &baseCasters = std::get<std::vector<ResolvedRasterDraw>>(resolved);
            std::vector<uint32_t>                                cascadeIndices;
            cascadeIndices.reserve(baseCasters.size());
            std::vector<DrawBindingContext::HoistedMaterialSet>     hoistedMaterials;
            std::vector<DrawBindingContext::PerDrawSet3Plan>        set3Plans;
            std::vector<DrawBindingContext::CachedShadowCasterSets> cachedCasterSets(baseCasters.size());
            std::vector<std::byte>                                  encodeScratch;
            for (uint32_t c = 0; c < kCascadeCount; ++c) {
                cascadeIndices.clear();
                if (c < shadowPlan->cascadeCount && shadowPlan->cascades[c].hasCasters) {
                    for (uint32_t idx = 0; idx < static_cast<uint32_t>(baseCasters.size()); ++idx) {
                        const auto &caster = baseCasters[idx];
                        if (!caster.worldBounds || CasterIntersectsShadowCascade(*shadowPlan, c, *caster.worldBounds)) {
                            cascadeIndices.push_back(idx);
                        }
                    }
                }
                if (cascadeIndices.empty()) {
                    if (const auto cleared = clearCascade(c); std::holds_alternative<FrameError>(cleared)) {
                        return cleared;
                    }
                    continue;
                }
                FrameRasterPass shadow;
                shadow.depth        = RasterDepthAttachment{.image = shadowHandle, .view = {.mip = 0, .layer = c}};
                shadow.profileLabel = "scene.shadow.csm";
                if (const auto result = drawBindings.BindShadowDraws(context, baseCasters, cascadeIndices, shadowPlan->cascades[c].projection, true,
                                                                     hoistedMaterials, set3Plans, cachedCasterSets, encodeScratch, shadow.draws);
                    std::holds_alternative<FrameError>(result)) {
                    return result;
                }
                if (const auto raster = context.Raster(std::move(shadow)); std::holds_alternative<FrameError>(raster)) {
                    return raster;
                }
            }
        } else {
            for (uint32_t c = 0; c < kCascadeCount; ++c) {
                if (const auto cleared = clearCascade(c); std::holds_alternative<FrameError>(cleared)) {
                    return cleared;
                }
            }
        }

        if (!shadowSampler) {
            Sampler::Descriptor sampler;
            sampler.minFilter = sampler.magFilter = Filter::NEAREST;
            sampler.mipmapMode                    = MipFilter::NEAREST;
            sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = WrapMode::CLAMP_TO_EDGE;
            const auto created                                                 = context.CreateSampler(sampler);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            shadowSampler = std::get<SamplerPtr>(created);
        }
        if (const auto written = lightingBindings.UniformData(shared::SceneLightingPassBindings::gSceneLighting, params);
            std::holds_alternative<FrameError>(written)) {
            return written;
        }
        if (const auto bound = lightingBindings.Image(
                shared::SceneLightingPassBindings::gShadowImage, shadowHandle,
                RasterImageView{.type = ImageViewType::VIEW_2D_ARRAY, .baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = kCascadeCount});
            std::holds_alternative<FrameError>(bound)) {
            return bound;
        }
        if (const auto res = lightingBindings.Sampler(shared::SceneLightingPassBindings::gShadowSampler, shadowSampler);
            std::holds_alternative<FrameError>(res)) {
            return res;
        }
        const auto uploadStorage = [&](const auto &slot, const std::vector<Vector4> &data) -> FrameOperationResult {
            auto uploaded = context.Upload(std::as_bytes(std::span{data}), BufferUsageFlagBit::STORAGE);
            if (const auto *error = std::get_if<FrameError>(&uploaded)) {
                return *error;
            }
            return lightingBindings.Storage(slot, std::get<RasterBufferRange>(uploaded));
        };
        if (const auto res = uploadStorage(shared::SceneLightingPassBindings::gSceneLights, clusterBuffers.lights);
            std::holds_alternative<FrameError>(res)) {
            return res;
        }
        if (const auto res = uploadStorage(shared::SceneLightingPassBindings::gLightClusters, clusterBuffers.clusters);
            std::holds_alternative<FrameError>(res)) {
            return res;
        }
        return environmentRenderer.Build(context, view, blackboard.environmentImages, blackboard.viewSettings, blackboard.medium,
                                         blackboard.mediumLighting, environmentBindings);
    }

    void ShadowAndLightingStage::Reset()
    {
        shadowSampler.Reset(nullptr);
        environmentRenderer.Reset();
    }

} // namespace sky::aurora
