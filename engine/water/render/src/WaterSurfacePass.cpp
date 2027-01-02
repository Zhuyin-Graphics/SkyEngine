//
// Created on 2026/12/29.
//

#include "WaterRenderInternal.h"

#include <algorithm>
#include <aurora/renderer/FrameSubpassChain.h>
#include <aurora/renderer/SceneMedium.h>
#include <cmath>
#include <string>

namespace sky::water {
    namespace detail {
        void FillDepthAnomalyParams(shared::WaterDepthParams  &depthParams,
                                    const WaterRenderBodyDraw &bodyDraw,
                                    double                     wavePhaseSeconds) noexcept
        {
            const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
            const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
            depthParams.anomalyMeta = {0.f, 0.f, static_cast<float>(wpCount), static_cast<float>(bwCount)};
            for (uint32_t i = 0u; i < wpCount; ++i) {
                const auto &wp   = bodyDraw.whirlpools[i];
                const float seam = wp.seamRadiusRatio * wp.outerRadius;
                const float mode = wp.enabled ? 1.f : 0.f;
                depthParams.whirlpoolGeom[i]           = {wp.centerXZ.x, wp.centerXZ.y, wp.outerRadius, wp.coreRadius};
                depthParams.whirlpoolSeamAndSpeed[i]   = {seam, wp.tangentialSpeed, wp.inflowSpeed, wp.drawdownDepth};
                depthParams.whirlpoolSpiralAndFlags[i] = {static_cast<float>(wp.spiralArms), wp.spiralTwist, wp.spiralWaveAmp, 0.f};
                depthParams.whirlpoolFoamAndSeed[i]    = {wp.foamIntensity, wp.throatMist, static_cast<float>(wp.seed), mode};
            }
            for (uint32_t i = 0u; i < bwCount; ++i) {
                const auto &bw    = bodyDraw.breakingWaves[i];
                const float phase = ResolveBreakingWavePhase(bw, wavePhaseSeconds);
                const float mode  = bw.enabled ? (bw.mode == BreakingWaveMode::PLUNGING_RIBBON ? 3.f : 1.f) : 0.f;
                depthParams.breakingPosAndDir[i]    = {bw.centerXZ.x, bw.centerXZ.y, bw.directionXZ.x, bw.directionXZ.y};
                depthParams.breakingShape[i]        = {bw.crestLength, bw.wavelength, bw.waveHeight, bw.curlStrength};
                depthParams.breakingTiming[i]       = {phase, bw.barrelThickness, bw.trailLength, mode};
                depthParams.breakingFoamAndSpray[i] = {bw.foamIntensity, bw.sprayIntensity, 0.f, 0.f};
            }
        }

        std::optional<aurora::FrameError> BuildDepthAttributes(const aurora::ShaderReflection               &reflection,
                                                               std::array<aurora::RasterVertexAttribute, 4> &outAttrs)
        {
            const auto &inputs = reflection.vertexInputs;
            struct AttrSpec {
                const char *semantic;
                uint32_t    semanticIndex;
                uint32_t    binding;
                uint32_t    offset;
            };
            constexpr std::array<AttrSpec, 4> kAttrs = {{
                {"POSITION", 0u, 0u, 0u},
                {"TEXCOORD", 0u, 0u, 16u},
                {"TEXCOORD", 1u, 1u, 0u},
                {"TEXCOORD", 2u, 1u, 16u},
            }};
            for (uint32_t idx = 0u; idx < kAttrs.size(); ++idx) {
                const auto       &spec        = kAttrs[idx];
                const std::string indexedName = std::string(spec.semantic) + std::to_string(spec.semanticIndex);
                const auto        found       = std::find_if(inputs.begin(), inputs.end(), [&](const auto &input) {
                    return (input.semantic == spec.semantic && input.semanticIndex == spec.semanticIndex) ||
                           input.semantic == indexedName;
                });
                if (found == inputs.end())
                    return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "WaterDepth vertex input is missing"};
                outAttrs[idx] = {found->location, spec.binding, spec.offset, aurora::Format::F_RGBA32, spec.semantic,
                                 spec.semanticIndex};
            }
            return {};
        }

        std::optional<aurora::FrameError> BindWaterDepthPass(const shared::WaterDepthParams &params,
                                                             const WaterDepthPassResources  &resources,
                                                             aurora::PassResourceBindings   &outBindings)
        {
            if (auto r = outBindings.UniformData(shared::WaterDepthPassBindings::gWaterDepthParams, params);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gSceneDepth, resources.sceneDepth);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFlowMap, resources.flowMap);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Sampler(shared::WaterDepthPassBindings::gFlowSampler, resources.flowSampler);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Sampler(shared::WaterDepthPassBindings::gDepthSampler, resources.depthSampler);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gDetailTex, resources.detailTex);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp0, resources.fftDisp[0]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp1, resources.fftDisp[1]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDisp2, resources.fftDisp[2]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv0, resources.fftDeriv[0]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv1, resources.fftDeriv[1]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            if (auto r = outBindings.Image(shared::WaterDepthPassBindings::gFftDeriv2, resources.fftDeriv[2]);
                std::holds_alternative<aurora::FrameError>(r))
                return std::get<aurora::FrameError>(r);
            return {};
        }

        void ResolveWaterLighting(const aurora::SceneStageViewContext &stage,
                                  const Vector3                       &cameraPos,
                                  Vector4                             &outSunDirAndIntensity,
                                  Vector4                             &outSunColorAndHasScene,
                                  Vector4                             &outSkyZenithAndAmbient,
                                  Vector4                             &outSkyHorizonAndTime,
                                  bool                                 hasSceneColor,
                                  double                               wavePhaseSeconds)
        {
            Vector3 sunDir{0.45f, 0.72f, 0.52f};
            Vector3 sunColor{1.0f, 0.96f, 0.88f};
            float   sunIntensity = 3.0f;

            const aurora::ScenePrimaryDirectionalLight resolvedLight =
                stage.primaryLight.valid ? stage.primaryLight
                                         : aurora::ResolvePrimaryDirectionalLight(stage.view, stage.medium.medium);
            if (resolvedLight.valid) {
                sunDir = NormalizeSafe(resolvedLight.directionToLight, sunDir);
                if (resolvedLight.intensity > 0.f) {
                    sunColor     = resolvedLight.color;
                    sunIntensity = resolvedLight.intensity;
                }
            }

            Vector3 skyHorizon{0.62f, 0.78f, 0.92f};
            Vector3 skyZenith{0.16f, 0.36f, 0.72f};
            float   ambient = 0.25f;

            if (stage.medium.medium != nullptr) {
                const auto   &medium = *stage.medium.medium;
                const Vector3 skyEst = aurora::EvaluateSceneSkyRadiance(medium, cameraPos);
                if (std::isfinite(skyEst.x) && std::isfinite(skyEst.y) && std::isfinite(skyEst.z) &&
                    (skyEst.x + skyEst.y + skyEst.z) > 1e-4f) {
                    skyZenith  = skyEst;
                    skyHorizon = skyEst * 1.45f + Vector3{0.15f, 0.22f, 0.28f};
                }
                ambient = std::clamp(medium.volume.ambient, 0.05f, 1.f);
            }

            sunDir                 = NormalizeSafe(sunDir, {0.45f, 0.72f, 0.52f});
            outSunDirAndIntensity  = {sunDir.x, sunDir.y, sunDir.z, sunIntensity};
            outSunColorAndHasScene = {sunColor.x, sunColor.y, sunColor.z, hasSceneColor ? 1.f : 0.f};
            outSkyZenithAndAmbient = {skyZenith.x, skyZenith.y, skyZenith.z, ambient};
            outSkyHorizonAndTime   = {skyHorizon.x, skyHorizon.y, skyHorizon.z, static_cast<float>(wavePhaseSeconds)};
        }
    } // namespace detail

    aurora::FrameOperationResult
    WaterRenderAccess::BuildSurfaceComposition(WaterRenderFeature                    &feature,
                                               aurora::FrameGraphBuildContext        &context,
                                               const aurora::SceneStageViewContext   &stage,
                                               const WaterRenderFrame                &frame,
                                               const aurora::BackendCapabilities     &caps,
                                               bool                                   useTileLocalRead,
                                               bool                                   hasSceneColor,
                                               bool                                   reverseDepth,
                                               uint32_t                               compositeDebugMode,
                                               uint32_t                               surfaceVarIdx,
                                               uint32_t                               reactiveVarIdx,
                                               const Matrix4                         &viewProj,
                                               const Matrix4                         &invViewProj,
                                               const Vector3                         &cameraPos,
                                               const Vector4                         &cameraVec,
                                               const Vector4                         &displayVec,
                                               const Vector4                         &depthPolicy,
                                               aurora::GraphImageHandle               detailTexHandle,
                                               std::vector<detail::PendingDepthDraw> &pendingDepthDraws)
    {
        // Capped half-resolution RGBA16_SFLOAT scene copy (max 1280x720) for refraction and SSR.
        aurora::GraphImageHandle sceneColorCopy;
        if (hasSceneColor && compositeDebugMode == 0u) {
            const float            copyScale = std::min(0.5f, std::min(1280.f / static_cast<float>(stage.extent.width),
                                                                       720.f / static_cast<float>(stage.extent.height)));
            const aurora::Extent2D halfExtent{
                std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(stage.extent.width) * copyScale))),
                std::max(1u, static_cast<uint32_t>(std::lround(static_cast<float>(stage.extent.height) * copyScale)))};
            aurora::Image::Descriptor copyDesc;
            copyDesc.format        = aurora::PixelFormat::RGBA16_SFLOAT;
            copyDesc.extent        = {halfExtent.width, halfExtent.height, 1u};
            copyDesc.usage         = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::SAMPLED;
            const auto createdCopy = context.CreateImage(copyDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdCopy))
                return *error;
            sceneColorCopy = std::get<aurora::GraphImageHandle>(createdCopy);

            aurora::FrameRasterPass copyPass;
            copyPass.color        = sceneColorCopy;
            copyPass.load         = aurora::LoadOp::DONT_CARE;
            copyPass.store        = aurora::StoreOp::STORE;
            copyPass.profileLabel = "water.scene.copy";

            aurora::RasterDraw copyDraw;
            copyDraw.shader  = feature.shaders[static_cast<uint32_t>(WaterRenderFeature::Program::SCENE_COPY)];
            copyDraw.command = {3u, 1u, 0u, 0u};
            copyDraw.scissor = {{0, 0}, halfExtent};

            aurora::PassResourceBindings copyBindings(shared::GetWaterSceneCopyPassReflection());
            if (auto result = copyBindings.Image(shared::WaterSceneCopyPassBindings::gSourceColor, stage.color);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Sampler(shared::WaterSceneCopyPassBindings::gSourceSampler, feature.sceneColorSampler);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            shared::WaterSceneCopyParams copyParams{};
            copyParams.depthPolicy  = depthPolicy;
            copyParams.dstInvExtent = {1.f / static_cast<float>(halfExtent.width), 1.f / static_cast<float>(halfExtent.height), 0.f, 0.f};
            if (auto result = copyBindings.UniformData(shared::WaterSceneCopyPassBindings::gCopyParams, copyParams);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Image(shared::WaterSceneCopyPassBindings::gSceneDepth, stage.depth);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            if (auto result = copyBindings.Sampler(shared::WaterSceneCopyPassBindings::gDepthSampler, feature.depthSampler);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            const aurora::PassResourceBindings *copyGroups[] = {&copyBindings};
            if (auto result = aurora::PassResourceBindings::Apply(context, copyDraw, copyGroups);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            copyPass.draws.push_back(std::move(copyDraw));
            if (auto result = context.Fullscreen(std::move(copyPass)); std::holds_alternative<aurora::FrameError>(result))
                return result;
        } else {
            auto fb = EnsurePersistentColor1x1(context, feature.sceneFallback, "water.scene.fallback", {0u, 0u, 0u, 255u},
                                               aurora::ClearValue{0.f, 0.f, 0.f, 1.f});
            if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                return *error;
            sceneColorCopy = std::get<aurora::GraphImageHandle>(fb);
        }

        // Transient G-buffer attachments lower to memoryless storage under TBDR.
        aurora::Image::Descriptor depthDesc;
        depthDesc.format        = aurora::PixelFormat::D32;
        depthDesc.extent        = {stage.extent.width, stage.extent.height, 1u};
        depthDesc.usage         = aurora::ImageUsageFlagBit::DEPTH_STENCIL;
        const auto createdDepth = context.CreateImage(depthDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdDepth))
            return *error;
        const auto waterDepthImage = std::get<aurora::GraphImageHandle>(createdDepth);

        aurora::Image::Descriptor dataDesc;
        dataDesc.format        = aurora::PixelFormat::RGBA16_SFLOAT;
        dataDesc.extent        = {stage.extent.width, stage.extent.height, 1u};
        dataDesc.usage         = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                                 aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdData = context.CreateImage(dataDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdData))
            return *error;
        const auto waterSurfaceDataImage = std::get<aurora::GraphImageHandle>(createdData);

        aurora::Image::Descriptor auxDesc;
        auxDesc.format        = aurora::PixelFormat::RGBA8_UNORM;
        auxDesc.extent        = {stage.extent.width, stage.extent.height, 1u};
        auxDesc.usage         = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                                aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdAux = context.CreateImage(auxDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdAux))
            return *error;
        const auto waterBodyAuxImage = std::get<aurora::GraphImageHandle>(createdAux);

        aurora::Image::Descriptor clipDepthDesc;
        clipDepthDesc.format        = aurora::PixelFormat::R32_SFLOAT;
        clipDepthDesc.extent        = {stage.extent.width, stage.extent.height, 1u};
        clipDepthDesc.usage         = aurora::ImageUsageFlagBit::RENDER_TARGET | aurora::ImageUsageFlagBit::INPUT_ATTACHMENT |
                                      aurora::ImageUsageFlagBit::SAMPLED;
        const auto createdClipDepth = context.CreateImage(clipDepthDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&createdClipDepth))
            return *error;
        const auto waterClipDepthImage = std::get<aurora::GraphImageHandle>(createdClipDepth);

        const float                 clearDepth = reverseDepth ? 0.f : 1.f;
        aurora::BackendCapabilities chainCaps  = caps;
        chainCaps.supportsTileLocalRead        = useTileLocalRead;
        chainCaps.supportsDepthTileLocalRead   = caps.supportsDepthTileLocalRead && useTileLocalRead;
        aurora::FrameSubpassChain chain(context, chainCaps);

        // Subpass 0: water.depth renders water geometry into 3 tile G-buffer slots and transient D32 depth.
        chain.Label("water.depth")
            .Append(waterSurfaceDataImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 0.f}, {},
                    std::nullopt, 0u)
            .Append(waterBodyAuxImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 0.f}, {},
                    std::nullopt, 1u)
            .Append(waterClipDepthImage, aurora::LoadOp::CLEAR, aurora::StoreOp::STORE, aurora::ClearValue{clearDepth, 0.f, 0.f, 0.f}, {},
                    std::nullopt, 2u)
            .Depth(waterDepthImage, aurora::LoadOp::CLEAR, aurora::StoreOp::DONT_CARE, clearDepth, false);

        for (auto &pending : pendingDepthDraws) {
            const aurora::PassResourceBindings *groups[] = {&pending.bindings};
            chain.Draw(std::move(pending.draw), groups);
        }

        // Subpass 1: water.surface reads tile G-buffer slots and blends onto stage.color.
        const auto                &shading     = frame.compositeShading;
        const uint32_t             activeDraws = frame.drawCount;
        shared::WaterSurfaceParams surfaceParams{};
        surfaceParams.viewProjection        = viewProj;
        surfaceParams.inverseViewProjection = invViewProj;
        surfaceParams.camera                = cameraVec;
        surfaceParams.display               = displayVec;
        surfaceParams.depthPolicy           = depthPolicy;
        surfaceParams.scattering            = {shading.scattering.deepColor.x, shading.scattering.deepColor.y,
                                               shading.scattering.deepColor.z, shading.scattering.subsurfaceIntensity};
        surfaceParams.absorption            = {shading.scattering.absorptionScale, shading.scattering.shallowColor.x,
                                               shading.scattering.shallowColor.y, shading.refraction.clarityDistance};
        surfaceParams.reflectionRefraction  = {shading.reflection.fresnelPower,
                                               shading.reflection.enabled ? shading.reflection.minReflectivity : 0.f,
                                               shading.reflection.enabled ? shading.reflection.ssrIntensity : 0.f,
                                               shading.refraction.enabled ? shading.refraction.distortionScale : 0.f};
        surfaceParams.foamParams            = {shading.foam.enabled ? shading.foam.crestFoamScale : 0.f,
                                               shading.foam.enabled ? shading.foam.wakeFoamScale : 0.f,
                                               shading.scattering.shallowColor.z, shading.foam.shorelineFoamWidth};
        surfaceParams.debugAndMisc          = {static_cast<float>(shading.debugView), frame.wind.x, frame.wind.z,
                                               static_cast<float>(frame.wavePhaseSeconds)};

        detail::ResolveWaterLighting(stage, cameraPos, surfaceParams.sunDirectionAndIntensity, surfaceParams.sunColorAndHasSceneColor,
                                     surfaceParams.skyZenithAndAmbient, surfaceParams.skyHorizonAndTime, hasSceneColor,
                                     frame.wavePhaseSeconds);
        surfaceParams.exposure = {stage.preExposure, stage.invPreExposure, 0.f, 0.f};

        for (uint32_t i = 0u; i < WaterStateLimits::MAX_RENDER_WATER_BODIES; ++i) {
            const auto &bs = (i < activeDraws) ? frame.draws[i].shading : shading;
            surfaceParams.bodyScattering[i]           = {bs.scattering.deepColor.x, bs.scattering.deepColor.y,
                                                         bs.scattering.deepColor.z, bs.scattering.subsurfaceIntensity};
            surfaceParams.bodyShallowAndAbsorb[i]     = {bs.scattering.shallowColor.x, bs.scattering.shallowColor.y,
                                                         bs.scattering.shallowColor.z, bs.scattering.absorptionScale};
            surfaceParams.bodySubsurfaceAndClarity[i] = {bs.scattering.subsurfaceColor.x, bs.scattering.subsurfaceColor.y,
                                                         bs.scattering.subsurfaceColor.z, bs.refraction.clarityDistance};
            surfaceParams.bodyReflectionRefraction[i] = {bs.reflection.fresnelPower,
                                                         bs.reflection.enabled ? bs.reflection.minReflectivity : 0.f,
                                                         bs.reflection.enabled ? bs.reflection.ssrIntensity : 0.f,
                                                         bs.refraction.enabled ? bs.refraction.distortionScale : 0.f};
            surfaceParams.bodyFoamAndRoughness[i]     = {bs.foam.tint.x, bs.foam.tint.y, bs.foam.tint.z, bs.reflection.roughness};
        }

        const auto        &surfaceShader = feature.surfaceShaders[surfaceVarIdx];
        aurora::RasterDraw surfaceDraw;
        surfaceDraw.shader  = surfaceShader;
        surfaceDraw.command = {3u, 1u, 0u, 0u};
        surfaceDraw.scissor = {{0, 0}, stage.extent};
        if (compositeDebugMode != 0u) {
            surfaceDraw.blend.blendEn = false;
        } else if (hasSceneColor) {
            surfaceDraw.blend.blendEn      = true;
            surfaceDraw.blend.srcColor     = aurora::BlendFactor::SRC_ALPHA;
            surfaceDraw.blend.dstColor     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.colorBlendOp = aurora::BlendOp::ADD;
            surfaceDraw.blend.srcAlpha     = aurora::BlendFactor::ZERO;
            surfaceDraw.blend.dstAlpha     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;
        } else {
            surfaceDraw.blend.blendEn      = true;
            surfaceDraw.blend.srcColor     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.dstColor     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.colorBlendOp = aurora::BlendOp::ADD;
            surfaceDraw.blend.srcAlpha     = aurora::BlendFactor::ONE;
            surfaceDraw.blend.dstAlpha     = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            surfaceDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;
        }

        const auto surfaceRefl = context.GetShaderReflection(surfaceShader);
        if (!surfaceRefl)
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterSurface shader reflection is unavailable"};
        aurora::PassResourceBindings surfaceBindings(*surfaceRefl);
        if (auto result = surfaceBindings.UniformData(shared::WaterSurfacePassBindings::gWaterSurface, surfaceParams);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gSceneDepth, stage.depth);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(shared::WaterSurfaceTileBindings::gWaterClipDepth, waterClipDepthImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(shared::WaterSurfaceTileBindings::gWaterSurfaceData, waterSurfaceDataImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Fetch(shared::WaterSurfaceTileBindings::gWaterBodyAux, waterBodyAuxImage);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gSceneColor, sceneColorCopy);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gSceneColorSampler, feature.sceneColorSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gDepthSampler, feature.depthSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Image(shared::WaterSurfacePassBindings::gDetailTex, detailTexHandle);
            std::holds_alternative<aurora::FrameError>(result))
            return result;
        if (auto result = surfaceBindings.Sampler(shared::WaterSurfacePassBindings::gDetailSampler, feature.flowSampler);
            std::holds_alternative<aurora::FrameError>(result))
            return result;

        const aurora::PassResourceBindings *surfaceGroups[] = {&surfaceBindings};
        chain.NextSubpass()
            .Label("water.surface")
            .Fetch(waterSurfaceDataImage)
            .Fetch(waterBodyAuxImage)
            .Fetch(waterClipDepthImage)
            .Append(stage.color, aurora::LoadOp::LOAD, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 1.f}, {}, std::nullopt,
                    3u)
            .Fullscreen(std::move(surfaceDraw), surfaceGroups);

        // Subpass 2: water.tsaa.reactive reuses tile gWaterSurfaceData when TSAA is active.
        if (stage.temporalResponse.graph) {
            const auto        &reactiveShader = feature.reactiveShaders[reactiveVarIdx];
            aurora::RasterDraw reactiveDraw;
            reactiveDraw.shader         = reactiveShader;
            reactiveDraw.command        = {3u, 1u, 0u, 0u};
            reactiveDraw.scissor        = {{0, 0}, stage.extent};
            reactiveDraw.blend.blendEn  = true;
            reactiveDraw.blend.srcColor = reactiveDraw.blend.dstColor = reactiveDraw.blend.srcAlpha = reactiveDraw.blend.dstAlpha =
                aurora::BlendFactor::ONE;
            reactiveDraw.blend.colorBlendOp = reactiveDraw.blend.alphaBlendOp = aurora::BlendOp::ADD;

            const auto reactiveRefl = context.GetShaderReflection(reactiveShader);
            if (!reactiveRefl)
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterReactive shader reflection is unavailable"};
            aurora::PassResourceBindings reactiveBindings(*reactiveRefl);
            if (auto result = reactiveBindings.Fetch(shared::WaterSurfaceTileBindings::gWaterSurfaceData, waterSurfaceDataImage);
                std::holds_alternative<aurora::FrameError>(result))
                return result;
            const aurora::PassResourceBindings *reactiveGroups[] = {&reactiveBindings};
            chain.NextSubpass()
                .Label("water.tsaa.reactive")
                .Fetch(waterSurfaceDataImage)
                .Append(stage.temporalResponse, aurora::LoadOp::LOAD, aurora::StoreOp::STORE, aurora::ClearValue{0.f, 0.f, 0.f, 1.f}, {},
                        std::nullopt, 4u)
                .Fullscreen(std::move(reactiveDraw), reactiveGroups);
        }

        return chain.End();
    }
} // namespace sky::water
