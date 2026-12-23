#include <aurora/pipeline/SceneRenderPipeline.h>

#include "GpuOcclusionSystem.h"
#include "SceneDecalRenderer.h"
#include "SceneEnvironmentPass.h"
#include "SceneGiPass.h"
#include "SceneHighlightRenderer.h"
#include "SceneLightingPass.h"
#include "ScenePostProcessRenderer.h"
#include "TransparentPass.h"
#include "stages/DecalStage.h"
#include "stages/DrawBindingContext.h"
#include "stages/GiStage.h"
#include "stages/HighlightStage.h"
#include "stages/OpaqueAndMotionStage.h"
#include "stages/PostProcessStage.h"
#include "stages/ShadowAndLightingStage.h"
#include "stages/TransparentStage.h"
#include "stages/TsaaStage.h"
#include <algorithm>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/RenderCommands.h>
#include <aurora/shader/GlobalVariantLayout.h>
#include <cmath>
#include <cstring>
#include <set>
#include <tuple>

namespace sky::aurora {
    namespace {
        bool MatchesViewExtension(const FrameExtensionPayload &payload, Name feature, ViewportId output)
        {
            return payload.feature == feature && std::ranges::find(payload.outputs, output) != payload.outputs.end();
        }

        struct SceneInput {
            uint32_t                hdr;
            float                   exposure, environmentIntensity;
            RenderExposureMode      exposureMode;
            uint32_t                referenceMedium;
            float                   lensTransmittance;
            RenderToneMapMode       toneMap;
            uint32_t                atmosphereMultipleScattering, cloudMultipleScattering;
            Vector3                 groundAlbedo;
            uint32_t                environmentEnabled;
            SceneGiSettings         gi;
            uint32_t                bloomEnabled;
            float                   bloomThreshold, bloomSoftKnee, bloomIntensity, bloomScatter, bloomClamp, bloomAnamorphicRatio;
            Vector3                 bloomAnamorphicTint;
            uint32_t                tsaaMode;
            float                   historyWeight, varianceGamma, sharpen;
            uint32_t                tsaaDebug, statistics;
            std::array<uint32_t, 3> images{};
        };
        static_assert(sizeof(Vector3) == 3 * sizeof(uint32_t) && sizeof(SceneGiSettings) == 20 * sizeof(uint32_t));
        static_assert(sizeof(SceneInput) == 52 * sizeof(uint32_t));

        std::optional<RendererError> ReadSceneSettings(const SceneInput &input, SceneViewSettings &settings)
        {
            if (input.bloomEnabled > 1)
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid bloom enabled flag"};
            if (input.tsaaMode >= static_cast<uint32_t>(SceneTsaaMode::END) || input.tsaaDebug >= static_cast<uint32_t>(SceneTsaaDebug::END) ||
                input.statistics > 1)
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid TSAA mode, debug view or statistics flag"};
            settings = {.hdr                          = input.hdr,
                        .exposure                     = input.exposure,
                        .environmentIntensity         = input.environmentIntensity,
                        .exposureMode                 = input.exposureMode,
                        .referenceMedium              = input.referenceMedium,
                        .lensTransmittance            = input.lensTransmittance,
                        .toneMap                      = input.toneMap,
                        .atmosphereMultipleScattering = input.atmosphereMultipleScattering,
                        .cloudMultipleScattering      = input.cloudMultipleScattering,
                        .groundAlbedo                 = input.groundAlbedo,
                        .environmentEnabled           = input.environmentEnabled,
                        .gi                           = input.gi,
                        .tsaa                         = {.mode          = static_cast<SceneTsaaMode>(input.tsaaMode),
                                                         .historyWeight = input.historyWeight,
                                                         .varianceGamma = input.varianceGamma,
                                                         .sharpen       = input.sharpen,
                                                         .debug         = static_cast<SceneTsaaDebug>(input.tsaaDebug),
                                                         .statistics    = input.statistics != 0},
                        .bloom                        = {.enabled         = input.bloomEnabled != 0,
                                                         .threshold       = input.bloomThreshold,
                                                         .softKnee        = input.bloomSoftKnee,
                                                         .intensity       = input.bloomIntensity,
                                                         .scatter         = input.bloomScatter,
                                                         .clamp           = input.bloomClamp,
                                                         .anamorphicRatio = input.bloomAnamorphicRatio,
                                                         .anamorphicTint  = input.bloomAnamorphicTint}};
            return {};
        }

        std::optional<RendererError> ValidateViewSettingsPayload(const FrameExtensionPayload &payload,
                                                                 SceneViewSettings           &outSettings,
                                                                 SceneEnvironmentInputs      &outEnvironment)
        {
            if (const auto *snap = CastExtensionSnapshot<SceneViewSnapshot>(payload.snapshot)) {
                if (payload.outputs.size() != 1) {
                    return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene view settings require one output"};
                }
                outSettings    = snap->settings;
                outEnvironment = snap->environment;
            } else {
                if (payload.outputs.size() != 1 || payload.resources.size() > 3 || payload.bytes.size() != sizeof(SceneInput)) {
                    return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Scene view settings require one output"};
                }
                SceneInput input;
                std::memcpy(&input, payload.bytes.data(), sizeof(input));
                if (const auto error = ReadSceneSettings(input, outSettings)) {
                    return error;
                }
                uint32_t used = 0;
                for (size_t i = 0; i < input.images.size(); ++i) {
                    const uint32_t index = input.images[i];
                    if (index > payload.resources.size()) {
                        return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment image index is invalid"};
                    }
                    if (index != 0u) {
                        used |= 1u << (index - 1u);
                        outEnvironment[i] = payload.resources[index - 1u];
                    }
                }
                if (used != (1u << payload.resources.size()) - 1u) {
                    return RendererError{.code = RendererErrorCode::INVALID_ARGUMENT, .message = "Environment input has unused resource versions"};
                }
            }
            if (auto error = ValidateSceneExposure(outSettings))
                return error;
            if (auto error = ValidateSceneGi(outSettings.gi))
                return error;
            if (payload.conservativeRasterVisibility != (outSettings.tsaa.mode == SceneTsaaMode::TSAA))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "TSAA requires conservative raster visibility"};
            if (payload.requireSceneGeometry != (outSettings.gi.enabled != 0))
                return RendererError{RendererErrorCode::INVALID_ARGUMENT, "GI requires matching scene geometry extraction"};
            if (!std::isfinite(outSettings.environmentIntensity) || outSettings.environmentIntensity < 0 || outSettings.environmentIntensity > 64) {
                return RendererError{.code    = RendererErrorCode::INVALID_ARGUMENT,
                                     .message = "Environment intensity must be finite and between 0 and 64"};
            }
            return {};
        }

        // Enforces load/store preservation on shared scene attachments during extension/contributor passes.
        class SceneExtensionContext final : public ForwardingFrameGraphBuildContext {
        public:
            SceneExtensionContext(FrameGraphBuildContext &context,
                                  GraphImageHandle        color,
                                  GraphImageHandle        depth,
                                  GraphImageHandle        temporalResponse = {},
                                  bool                    readOnly         = false)
                : ForwardingFrameGraphBuildContext(context), color(color), depth(depth), temporalResponse(temporalResponse), readOnly(readOnly)
            {
            }
            using ForwardingFrameGraphBuildContext::Copy;
            FrameOperationResult Copy(BufferImageCopyPass pass) override
            {
                if (pass.direction == ImageCopyDirection::BUFFER_TO_IMAGE && IsSceneAttachment(pass.image))
                    return InvalidAttachmentWrite();
                return target.Copy(std::move(pass));
            }
            FrameOperationResult Raster(FrameRasterPass pass) override
            {
                if (const auto error = ValidateAttachments(pass))
                    return *error;
                return target.Raster(std::move(pass));
            }
            FrameOperationResult Compute(FrameComputePass pass) override
            {
                if (const auto error = ValidateBindingGroups(pass.shader.Get(), pass.groups))
                    return *error;
                for (const auto &image : ResolveComputeBindings(pass).images)
                    if (IsSceneAttachment(image.image) && !PreservesAttachment(image.access))
                        return InvalidAttachmentWrite();
                return target.Compute(std::move(pass));
            }
            FrameOperationResult Custom(FrameCustomPass pass) override
            {
                for (const auto &image : pass.images)
                    if (IsSceneAttachment(image.image) && !PreservesAttachment(image.access))
                        return InvalidAttachmentWrite();
                return target.Custom(std::move(pass));
            }
            FrameOperationResult ClearImage(ClearImagePass pass) override
            {
                if (IsSceneAttachment(pass.image))
                    return InvalidAttachmentWrite();
                return target.ClearImage(std::move(pass));
            }

        private:
            FrameError InvalidAttachmentWrite() const
            {
                return {FrameErrorCode::INVALID_ARGUMENT,
                        readOnly ? "Scene metering cannot write scene attachments" : "Scene extensions must load and preserve shared attachments"};
            }
            bool PreservesAttachment(FrameAccessMode access) const
            {
                return access == FrameAccessMode::READ || (!readOnly && access == FrameAccessMode::READ_WRITE);
            }
            bool IsSceneAttachment(GraphImageHandle image) const
            {
                return (color.graph != 0 && image == color) || (depth.graph != 0 && image == depth) ||
                       (temporalResponse.graph != 0 && image == temporalResponse);
            }
            std::optional<FrameError> ValidateAttachments(const FrameRasterPass &pass) const
            {
                const auto resolvedColors = ResolveColorAttachments(pass);
                if (const auto *error = std::get_if<FrameError>(&resolvedColors))
                    return *error;
                const auto &resolved = std::get<ResolvedRasterColors>(resolvedColors);
                for (uint32_t i = 0; i < resolved.count; ++i) {
                    const auto &att = resolved.attachments[i];
                    if (att.resolve && IsSceneAttachment(att.resolve->image))
                        return InvalidAttachmentWrite();
                    if (readOnly && IsSceneAttachment(att.image))
                        return InvalidAttachmentWrite();
                    if (((color.graph != 0 && att.image == color) || (temporalResponse.graph != 0 && att.image == temporalResponse)) &&
                        (att.load != LoadOp::LOAD || att.store != StoreOp::STORE))
                        return InvalidAttachmentWrite();
                }
                if ((pass.depth && pass.depth->resolve && IsSceneAttachment(pass.depth->resolve->image)) ||
                    (readOnly && pass.depth && IsSceneAttachment(pass.depth->image)))
                    return InvalidAttachmentWrite();
                if (pass.depth && depth.graph != 0 && pass.depth->image == depth && (pass.depth->load != LoadOp::LOAD || pass.depth->store != StoreOp::STORE))
                    return InvalidAttachmentWrite();
                return {};
            }
            GraphImageHandle color, depth, temporalResponse;
            bool             readOnly = false;
        };

        class SceneRenderPipelineImpl final : public IFrameGraphFeature {
        public:
            SceneRenderPipelineImpl(Name name, ShaderResources inShaders, const SceneRenderPipelineConfig &inConfig)
                : name(name), shaders(std::move(inShaders)), config(inConfig), shadowLightingStage(inConfig.environment)
            {
                if (!shaders.sources) {
                    shaders.sources = std::make_shared<ShaderFileSystem>();
                }
            }

            Name GetName() const override
            {
                return name;
            }
            bool SupportsSceneExtensions() const override
            {
                return true;
            }

            std::optional<RendererError> Validate(const FrameExtensionPayload &payload) const override
            {
                if (IsSceneHighlightInput(payload))
                    return ValidateSceneHighlightInput(payload);
                if (IsSceneDecalInput(payload))
                    return ValidateSceneDecalInput(payload);
                if (IsScenePostProcessInput(payload))
                    return ValidateScenePostProcessInput(payload);
                SceneViewSettings      settings;
                SceneEnvironmentInputs environmentImages;
                return ValidateViewSettingsPayload(payload, settings, environmentImages);
            }

            FrameOperationResult Prepare(FrameFeaturePrepareContext &context) override
            {
                if (const auto error = ValidateSceneEnvironmentQuality(shadowLightingStage.GetQuality()))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                const auto info = context.GetRendererInfo();
                if (preparedInfo && (preparedInfo->backend != info.backend || preparedInfo->deviceEpoch != info.deviceEpoch))
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Scene feature must belong to one renderer device epoch"};
                PipelineLayout();
                if (!pipelineReady)
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, pipelineError};

                bool                           highlight = false, decals = false, authoredSpecular = false, temporal = false;
                PostProcessStage::Requirements postReq;
                std::vector<ViewportId>        giOutputs;
                SceneGiRenderer::Requirements  giReq;

                for (const auto &payload : context.GetInputs().prepared->extensions) {
                    if (payload.feature != name)
                        continue;
                    if (IsSceneHighlightInput(payload)) {
                        highlight = true;
                    } else if (IsSceneDecalInput(payload)) {
                        decals = true;
                    } else if (IsScenePostProcessInput(payload)) {
                        ScenePostProcessRenderer::Requirements ppReq;
                        if (const auto error = ScenePostProcessRenderer::InspectRequirements(payload, ppReq))
                            return *error;
                        postReq.gtao |= ppReq.gtao;
                        postReq.ssr |= ppReq.ssr;
                    } else {
                        SceneViewSettings      settings;
                        SceneEnvironmentInputs envImgs;
                        if (const auto error = ValidateViewSettingsPayload(payload, settings, envImgs))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                        postReq.hdr |= settings.hdr != 0;
                        temporal |= settings.tsaa.mode == SceneTsaaMode::TSAA;
                        postReq.bloom |= settings.hdr != 0 && settings.bloom.enabled && settings.bloom.intensity > 0.f;
                        if (settings.gi.enabled) {
                            giOutputs.insert(giOutputs.end(), payload.outputs.begin(), payload.outputs.end());
                            giReq.probes |= settings.gi.method == SceneGiMethod::PROBES;
                            giReq.vct |= settings.gi.method == SceneGiMethod::VCT;
                            giReq.cachedVct |= settings.gi.method == SceneGiMethod::VCT_PROBES;
                        }
                        authoredSpecular |= settings.environmentEnabled != 0 && envImgs[1].has_value();
                    }
                }

                if (temporal) {
                    if (const auto r = tsaaStage.Prepare(context, shaders); std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (const auto r = giStage.Prepare(context, shaders, giOutputs, giReq); std::holds_alternative<FrameError>(r))
                    return r;
                if (postReq.ssr) {
                    if (const auto r = occlusionSystem.Prepare(context, shaders, {.hiZ = true, .gpuCull = false});
                        std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (const auto r = postProcessStage.Prepare(context, shaders, postReq); std::holds_alternative<FrameError>(r))
                    return r;
                if (postReq.hdr) {
                    transparentStage.PrepareSceneCopy(context, shaders);
                }
                if (highlight) {
                    if (const auto r = highlightStage.Prepare(context, shaders); std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (decals) {
                    if (const auto r = decalStage.Prepare(context, shaders); std::holds_alternative<FrameError>(r))
                        return r;
                }

                bool physicalSky = false, physicalMedium = false, physicalCloud = false;
                trackedContributors.clear();
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name)
                        continue;
                    if (entry.extension->AsStageContributor() != nullptr) {
                        trackedContributors.push_back(entry.extension);
                    }
                    for (const auto &payload : context.GetInputs().prepared->extensions) {
                        if (payload.feature != entry.extension->GetName())
                            continue;
                        bool hasSkyGeometry = false;
                        for (const auto &view : context.GetInputs().prepared->views) {
                            if (std::ranges::find(payload.outputs, view.view.output) == payload.outputs.end())
                                continue;
                            const bool hasViewExtensions = HasSceneExtensionsInInputs(context.GetInputs(), view.view.output, false);
                            if (view.draws.empty() && !hasViewExtensions)
                                continue;
                            SceneViewSettings      settings;
                            SceneEnvironmentInputs images;
                            if (const auto error = ReadViewSettings(context.GetInputs(), view.view.output, settings, images))
                                return *error;
                            hasSkyGeometry |= settings.environmentEnabled != 0;
                        }
                        const auto *mediumProvider = AsSceneMediumProvider(*entry.extension);
                        if (!mediumProvider)
                            continue;
                        const auto described = mediumProvider->DescribeMedium(payload);
                        if (const auto *error = std::get_if<RendererError>(&described))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                        const auto &medium   = std::get<std::optional<SceneHeightFog>>(described);
                        const bool  physical = medium && medium->volume.steps != 0;
                        physicalMedium |= physical;
                        physicalSky |= physical && hasSkyGeometry;
                        physicalCloud |= physical && medium->volume.cloudCoverage > 0.f && medium->volume.cloudExtinction > 0.f;
                    }
                }

                if (const auto r = shadowLightingStage.Prepare(context, shaders, physicalSky, authoredSpecular, physicalMedium, physicalCloud);
                    std::holds_alternative<FrameError>(r))
                    return r;

                preparedInfo = info;
                return FrameOperationComplete{};
            }

            FrameOperationResult BuildFrame(FrameGraphBuildContext &, const FrameExtensionPayload &) override
            {
                return FrameOperationComplete{};
            }

            FrameOperationResult BuildView(FrameGraphBuildContext &context, const PreparedViewData &view) override
            {
                const auto target = context.GetOutput(view.view.output);
                if (!target) {
                    return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = "Scene pass requires its view output"};
                }
                if (!pipelineReady || !preparedInfo) {
                    return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Scene feature was not prepared before graph construction"};
                }

                drawBindings.BeginView(context.GetInputs().lease, target->color.graph);

                SceneBlackboard bb{};
                bb.target               = *target;
                bb.extent               = target->output.extent;
                bb.color                = target->color;
                bb.reverseDepth         = view.view.depthMode == RenderDepthMode::REVERSE;
                // Skip desktop depth prepass only on TBDR hardware with memoryless transient attachments.
                bb.tbdrSkipDepthPrepass = context.GetDeviceCapability().supportsMemoryless;
                bb.sceneToLogical       = RenderIdentityMatrix();
                bb.sceneToLogical.v[5]  = -1.f;
                bb.stableProjection     = view.view.projection;
                bb.jitteredProjection   = view.view.projection;
                bb.stableViewProjection = target->logicalToClip * bb.sceneToLogical * view.view.projection * view.view.view;
                bb.jitteredViewProjection = bb.stableViewProjection;
                bb.cameraPosition       = {view.view.cameraPosition.x, view.view.cameraPosition.y, view.view.cameraPosition.z, 1.f};

                if (auto r = ReadSceneMedium(context, view, bb.medium); std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto error = ReadViewSettings(context.GetInputs(), view.view.output, bb.viewSettings, bb.environmentImages))
                    return *error;

                if (bb.medium) {
                    bb.medium->volume.cachedLighting =
                        bb.medium->volume.steps != 0 && bb.viewSettings.referenceMedium == 0 && shadowLightingStage.GetQuality().cachedLighting;
                    bb.medium->volume.atmosphereMultipleScattering =
                        bb.medium->volume.steps != 0 && bb.viewSettings.atmosphereMultipleScattering != 0;
                    bb.medium->volume.cloudMultipleScattering = bb.viewSettings.cloudMultipleScattering != 0;
                    bb.medium->volume.groundAlbedo            = bb.viewSettings.groundAlbedo;
                    bb.medium->volume.skyRadiance =
                        bb.medium->volume.atmosphereMultipleScattering ? Vector3{} : EvaluateSceneSkyRadiance(*bb.medium, bb.medium->volume.lightingCacheOrigin);
                }
                bb.dynamicSky = bb.viewSettings.environmentEnabled && bb.medium && bb.medium->volume.steps && !bb.environmentImages[0] &&
                                !bb.environmentImages[1];
                const auto pipelineValues = PipelineValues();

                auto resolvedOpaque = context.ResolveDraws(Name("opaque"), {.offset = {0, 0}, .extent = bb.extent}, PreparedDrawList::VISIBLE,
                                                           &pipelineValues);
                if (const auto *error = std::get_if<FrameError>(&resolvedOpaque))
                    return *error;
                bb.opaqueDraws = std::get<std::vector<ResolvedRasterDraw>>(std::move(resolvedOpaque));

                auto resolvedTransparent = context.ResolveDraws(Name("transparent"), {.offset = {0, 0}, .extent = bb.extent},
                                                                PreparedDrawList::VISIBLE, &pipelineValues);
                if (const auto *error = std::get_if<FrameError>(&resolvedTransparent))
                    return *error;
                bb.transparentDraws = std::get<std::vector<ResolvedRasterDraw>>(std::move(resolvedTransparent));

                const auto decalInput = ReadSceneDecalInput(context, name, view.view.output);
                if (const auto *error = std::get_if<FrameError>(&decalInput))
                    return *error;
                bb.decals = std::get<std::vector<SceneDecalDesc>>(decalInput);

                const auto postInput = ReadScenePostProcessInput(context, name, view.view.output);
                if (const auto *error = std::get_if<FrameError>(&postInput))
                    return *error;
                bb.postSettings = std::get<ScenePostProcessSettings>(postInput);

                const auto highlightInput = ReadSceneHighlightInput(context, name, view.view.output);
                if (const auto *error = std::get_if<FrameError>(&highlightInput))
                    return *error;
                const auto &highlight = std::get<SceneHighlightData>(highlightInput);
                bb.highlightStyle     = highlight.style;
                if (!highlight.entities.empty()) {
                    const auto key = [](const RenderEntityRef &id) {
                        return std::tuple{id.scene.index, id.scene.generation, id.entity.index, id.entity.generation};
                    };
                    std::set<decltype(key(RenderEntityRef{}))> selectedIds;
                    for (const auto &id : highlight.entities)
                        selectedIds.insert(key(id));
                    for (const auto &draw : bb.opaqueDraws)
                        if (selectedIds.contains(key(draw.entity)))
                            bb.selectedDraws.push_back(draw);
                }

                for (const auto &td : bb.transparentDraws) {
                    bb.transparentUsesSceneColor |= DrawBindingContext::ShaderDeclaresSlot(
                        *td.draw.shader, shared::TransparentPassBindings::gSceneColor.set, shared::TransparentPassBindings::gSceneColor.binding);
                    bb.transparentUsesSceneDepth |= DrawBindingContext::ShaderDeclaresSlot(
                        *td.draw.shader, shared::TransparentPassBindings::gSceneDepth.set, shared::TransparentPassBindings::gSceneDepth.binding);
                    bb.transparentUsesDepthAttachment |= td.draw.depth.test || td.draw.depth.write;
                    bb.transparentWritesDepth |= td.draw.depth.write;
                }
                const bool transparentNeedsDepth = bb.transparentUsesDepthAttachment || bb.transparentUsesSceneDepth;

                const bool temporal = bb.viewSettings.tsaa.mode == SceneTsaaMode::TSAA;
                bb.fullPrecision    = bb.viewSettings.exposureMode == RenderExposureMode::EV100 || (bb.medium && bb.medium->volume.steps != 0);
                bb.hdrFormat        = bb.fullPrecision ? PixelFormat::RGBA32_SFLOAT : PixelFormat::RGBA16_SFLOAT;

                std::optional<SceneTsaaRenderer::Session> temporalSession;
                std::vector<ResolvedRasterDraw>           temporalDraws;
                PreparedViewData                          jitteredView;
                if (temporal) {
                    auto begin = tsaaStage.Begin(context, view, bb);
                    if (const auto *error = std::get_if<FrameError>(&begin))
                        return *error;
                    temporalSession              = std::get<SceneTsaaRenderer::Session>(std::move(begin));
                    temporalDraws                = bb.opaqueDraws;
                    jitteredView                 = view;
                    jitteredView.view.projection = temporalSession->projection;
                } else {
                    tsaaStage.Disable(context.GetInputs().prepared->packetSequence, view.id);
                }

                bb.hdr = (bb.viewSettings.hdr != 0u) &&
                         (temporal || !bb.opaqueDraws.empty() || !bb.transparentDraws.empty() || !bb.decals.empty() || bb.postSettings.AnyEnabled() ||
                          HasSceneExtensions(context, view.view.output, false));
                if (bb.transparentUsesSceneColor && !bb.hdr) {
                    return FrameError{.code    = FrameErrorCode::UNSUPPORTED,
                                      .message = "Refractive transparent materials require HDR scene rendering"};
                }
                if (bb.hdr) {
                    if (bb.target.exportRequested) {
                        return FrameError{.code    = FrameErrorCode::UNSUPPORTED,
                                          .message = "HDR scene output requires exclusive scene ownership before compositing"};
                    }
                    Image::Descriptor colorDesc;
                    colorDesc.format = bb.hdrFormat;
                    colorDesc.extent = {.width = bb.extent.width, .height = bb.extent.height, .depth = 1};
                    colorDesc.usage  = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
                    const auto img   = context.CreateImage(colorDesc);
                    if (const auto *error = std::get_if<FrameError>(&img))
                        return *error;
                    bb.color = std::get<GraphImageHandle>(img);
                }

                const auto &activeView = temporalSession ? jitteredView : view;

                // Stage 1: PRE_VIEW_COMPUTE (Medium LUTs, GI/VCT, and PRE_VIEW_COMPUTE stage contributors)
                if (const auto r = shadowLightingStage.BuildLightingResources(context, bb); std::holds_alternative<FrameError>(r))
                    return r;
                PassResourceBindings lighting(shared::GetSceneLightingPassReflection());
                PassResourceBindings environment(shared::GetSceneEnvironmentPassReflection());
                PassResourceBindings gi(shared::GetSceneGiPassReflection());
                if (const auto r = giStage.Build(context, view, bb, gi); std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::PRE_VIEW_COMPUTE, context, activeView, bb, false);
                    std::holds_alternative<FrameError>(r))
                    return r;

                // Stage 2: SHADOW (Clustered lights, CSM shadow atlas, Sky IBL, and SHADOW stage contributors)
                const auto isLitDraw = [](const ResolvedRasterDraw &draw) {
                    return DrawBindingContext::ShaderDeclaresSlot(*draw.draw.shader, shared::SceneLightingPassBindings::gSceneLighting.set,
                                                                  shared::SceneLightingPassBindings::gSceneLighting.binding);
                };
                const bool hasShadowContributors       = HasStageContributor(context, view.view.output, RenderStage::SHADOW);
                const bool hasOpaqueContributors       = HasStageContributor(context, view.view.output, RenderStage::OPAQUE);
                const bool hasDepthPrepassContributors = HasStageContributor(context, view.view.output, RenderStage::DEPTH_PREPASS);
                const bool hasLitDraws = std::ranges::any_of(bb.opaqueDraws, isLitDraw) || std::ranges::any_of(bb.transparentDraws, isLitDraw) ||
                                         hasShadowContributors || hasOpaqueContributors;
                if (hasLitDraws) {
                    if (const auto r = shadowLightingStage.BuildLightingAndShadows(context, view, bb, drawBindings, pipelineValues, lighting,
                                                                                   environment, hasShadowContributors);
                        std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (const auto r = DispatchStageContributors(RenderStage::SHADOW, context, activeView, bb, false);
                    std::holds_alternative<FrameError>(r))
                    return r;

                const bool needDepth = temporal || !bb.selectedDraws.empty() || !bb.decals.empty() || bb.postSettings.gtao.enabled ||
                                       bb.postSettings.ssr.enabled || HasSceneExtensions(context, view.view.output, true) || transparentNeedsDepth;
                const bool needSampledDepth = temporal || !bb.selectedDraws.empty() || !bb.decals.empty() || bb.postSettings.gtao.enabled ||
                                              bb.postSettings.ssr.enabled || HasSceneExtensions(context, view.view.output, true, true) ||
                                              bb.transparentUsesSceneDepth;

                // Stage 3: DEPTH_PREPASS (optional desktop; skipped automatically on mobile TBDR)
                if (const auto r = opaqueStage.BuildDepthPrepass(context, bb, drawBindings, pipelineValues, config.enableDepthPrepass,
                                                                 needSampledDepth, hasDepthPrepassContributors);
                    std::holds_alternative<FrameError>(r))
                    return r;
                if (!bb.tbdrSkipDepthPrepass && config.enableDepthPrepass) {
                    if (const auto r = DispatchStageContributors(RenderStage::DEPTH_PREPASS, context, activeView, bb, true);
                        std::holds_alternative<FrameError>(r))
                        return r;
                }

                // Stage 4: OPAQUE
                if (const auto r = opaqueStage.BuildOpaque(context, bb, drawBindings, lighting, environment, gi, needDepth, needSampledDepth);
                    std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::OPAQUE, context, activeView, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;

                // Stage 5: DECAL (projected screen-space AABB scissors over complete sceneDepth)
                if (const auto r = decalStage.Build(context, view, bb); std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::DECAL, context, activeView, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;

                // Stage 6: LIGHTING_AND_AO (GTAO on opaque HDR color with aligned depth, before sky & transparent)
                if (const auto r = postProcessStage.BuildGtao(context, view, bb); std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::LIGHTING_AND_AO, context, activeView, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;

                // TSAA motion vectors & reactive mask initialization
                if (temporalSession) {
                    if (const auto r = tsaaStage.BuildMotionAndReactiveMask(context, view, *temporalSession, bb, drawBindings, temporalDraws);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    for (const auto &entry : context.GetInputs().sceneExtensions) {
                        if (entry.scene != name)
                            continue;
                        for (const auto &payload : context.GetInputs().prepared->extensions) {
                            if (MatchesViewExtension(payload, entry.extension->GetName(), view.view.output)) {
                                const auto response = entry.extension->GetTemporalResponse();
                                bb.unknownTemporalResponse |=
                                    response != SceneTemporalResponse::STABLE && response != SceneTemporalResponse::REACTIVE;
                            }
                        }
                    }
                }

                // Stage 7: SKY_AND_MEDIUM (multi-stage contributors + backward-compatible legacy ISceneRenderExtensions)
                if (const auto r = DispatchStageContributors(RenderStage::SKY_AND_MEDIUM, context, activeView, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = BuildLegacySceneExtensions(context, activeView, bb); std::holds_alternative<FrameError>(r))
                    return r;

                // Stage 8 (TRANSPARENT) & Stage 9 (TEMPORAL_RESOLVE)
                if (temporalSession) {
                    // Reactive transparent contributors (e.g. particles) write color + reactiveMask before TSAA resolve.
                    if (const auto r = DispatchStageContributors(RenderStage::TRANSPARENT, context, activeView, bb, true, ContributorFilter::REACTIVE_ONLY);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    if (const auto r = MeasureSceneExtensions(context, activeView, bb); std::holds_alternative<FrameError>(r))
                        return r;
                    const bool runPostTsaaTransparent = !bb.transparentDraws.empty() && bb.viewSettings.tsaa.debug == SceneTsaaDebug::COMPOSITE;
                    const bool detachDisplayOutput =
                        runPostTsaaTransparent || HasStageContributor(context, view.view.output, RenderStage::TEMPORAL_RESOLVE) ||
                        HasStageContributor(context, view.view.output, RenderStage::TRANSPARENT, ContributorFilter::NON_REACTIVE_ONLY);
                    if (const auto r = tsaaStage.Resolve(context, *temporalSession, bb, detachDisplayOutput);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    if (const auto r = DispatchStageContributors(RenderStage::TEMPORAL_RESOLVE, context, activeView, bb, true);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    if (runPostTsaaTransparent) {
                        if (transparentNeedsDepth) {
                            if (const auto r = opaqueStage.EnsureStableDepth(context, bb, drawBindings, pipelineValues, temporalDraws, lighting,
                                                                             environment, gi);
                                std::holds_alternative<FrameError>(r))
                                return r;
                        }
                        const GraphImageHandle activeDepth = transparentNeedsDepth ? bb.stableDepth : bb.sceneDepth;
                        if (const auto r = transparentStage.Build(context, view, preparedInfo->backend, bb, drawBindings, activeDepth, lighting,
                                                                  environment, gi);
                            std::holds_alternative<FrameError>(r))
                            return r;
                    }
                    if (const auto r = DispatchStageContributors(RenderStage::TRANSPARENT, context, view, bb, true, ContributorFilter::NON_REACTIVE_ONLY);
                        std::holds_alternative<FrameError>(r))
                        return r;
                } else {
                    if (const auto r = transparentStage.Build(context, view, preparedInfo->backend, bb, drawBindings, bb.sceneDepth, lighting,
                                                              environment, gi);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    if (const auto r = DispatchStageContributors(RenderStage::TRANSPARENT, context, view, bb, true);
                        std::holds_alternative<FrameError>(r))
                        return r;
                    if (const auto r = MeasureSceneExtensions(context, activeView, bb); std::holds_alternative<FrameError>(r))
                        return r;
                }

                // Stage 10: POST_PROCESS (SSR with aligned stable depth -> Bloom -> ToneMap)
                if (bb.hdr && bb.postSettings.ssr.enabled && temporalSession) {
                    if (const auto r = opaqueStage.EnsureStableDepth(context, bb, drawBindings, pipelineValues, temporalDraws, lighting,
                                                                     environment, gi);
                        std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (const auto r = postProcessStage.BuildPostProcessAndToneMap(context, view, occlusionSystem, bb);
                    std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::POST_PROCESS, context, view, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;

                // Stage 11: OVERLAY_AND_UI (Selection Highlight supporting static/skinned/instanced + Overlay contributors)
                if (temporalSession && !bb.selectedDraws.empty()) {
                    if (const auto r = opaqueStage.EnsureStableDepth(context, bb, drawBindings, pipelineValues, temporalDraws, lighting,
                                                                     environment, gi);
                        std::holds_alternative<FrameError>(r))
                        return r;
                }
                if (const auto r = highlightStage.Build(context, view, bb, drawBindings); std::holds_alternative<FrameError>(r))
                    return r;
                if (const auto r = DispatchStageContributors(RenderStage::OVERLAY_AND_UI, context, view, bb, true);
                    std::holds_alternative<FrameError>(r))
                    return r;

                return context.Export(bb.target.color);
            }

            void OnFrameSubmitted(uint64_t sequence) override
            {
                drawBindings.ClearPerFrameCaches();
                giStage.OnFrameSubmitted(sequence);
                tsaaStage.OnFrameSubmitted(sequence);
                ForEachContributor([sequence](IRenderStageContributor &c) { c.OnFrameCommitted(sequence); });
            }

            void OnFrameDiscarded(uint64_t sequence) override
            {
                drawBindings.ClearPerFrameCaches();
                giStage.OnFrameDiscarded(sequence);
                tsaaStage.OnFrameDiscarded(sequence);
                ForEachContributor([sequence](IRenderStageContributor &c) { c.OnFrameDiscarded(sequence); });
            }

            void OnViewDestroyed(ViewId view) override
            {
                giStage.OnViewDestroyed(view);
                tsaaStage.OnViewDestroyed(view);
                ForEachContributor([view](IRenderStageContributor &c) { c.OnViewDestroyed(view); });
            }

            void OnSceneDestroyed(SceneId scene) override
            {
                giStage.OnSceneDestroyed(scene);
                tsaaStage.OnSceneDestroyed(scene);
                ForEachContributor([scene](IRenderStageContributor &c) { c.OnSceneDestroyed(scene); });
            }

            void OnEnabledChanged(bool) override
            {
                drawBindings.ClearPerFrameCaches();
                tsaaStage.Reset();
            }

            void OnRetired() override
            {
                ForEachContributor([](IRenderStageContributor &c) { c.OnDeviceReset(); });
                trackedContributors.clear();
                drawBindings.Reset();
                highlightStage.Reset();
                decalStage.Reset();
                postProcessStage.Reset();
                occlusionSystem.Reset();
                preparedInfo.reset();
                shadowLightingStage.Reset();
                giStage.Reset();
                tsaaStage.Reset();
                transparentStage.Reset();
            }

        private:
            template <class Fn>
            void ForEachContributor(Fn &&fn)
            {
                for (auto it = trackedContributors.begin(); it != trackedContributors.end();) {
                    if (auto locked = it->lock()) {
                        if (auto *contributor = locked->AsStageContributor()) {
                            fn(*contributor);
                        }
                        ++it;
                    } else {
                        it = trackedContributors.erase(it);
                    }
                }
            }

            bool HasSceneExtensionsInInputs(const FrameBuildInputs &inputs, ViewportId output, bool requireDepth, bool requireSampling = false) const
            {
                for (const auto &entry : inputs.sceneExtensions) {
                    if (entry.scene != name || (requireDepth && !entry.extension->RequiresDepth() && !entry.extension->RequiresSampledDepth()) ||
                        (requireSampling && !entry.extension->RequiresSampledDepth()))
                        continue;
                    for (const auto &payload : inputs.prepared->extensions)
                        if (MatchesViewExtension(payload, entry.extension->GetName(), output))
                            return true;
                }
                return false;
            }

            bool HasSceneExtensions(const FrameGraphBuildContext &context, ViewportId output, bool requireDepth, bool requireSampling = false) const
            {
                return HasSceneExtensionsInInputs(context.GetInputs(), output, requireDepth, requireSampling);
            }

            enum class ContributorFilter : uint8_t { ALL, REACTIVE_ONLY, NON_REACTIVE_ONLY, END };

            bool HasStageContributor(const FrameGraphBuildContext &context,
                                     ViewportId                    output,
                                     RenderStage                   stage,
                                     ContributorFilter             filter = ContributorFilter::ALL) const
            {
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name)
                        continue;
                    auto *contributor = entry.extension->AsStageContributor();
                    if (!contributor || !HasStage(contributor->GetStageMask(), stage))
                        continue;
                    const bool isReactive = contributor->GetTemporalResponse() == SceneTemporalResponse::REACTIVE;
                    if ((filter == ContributorFilter::REACTIVE_ONLY && !isReactive) ||
                        (filter == ContributorFilter::NON_REACTIVE_ONLY && isReactive))
                        continue;
                    for (const auto &payload : context.GetInputs().prepared->extensions)
                        if (MatchesViewExtension(payload, contributor->GetName(), output))
                            return true;
                }
                return false;
            }

            FrameOperationResult ReadSceneMedium(FrameGraphBuildContext &context, const PreparedViewData &view, std::optional<SceneHeightFog> &medium)
            {
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name)
                        continue;
                    const auto *mediumProvider = AsSceneMediumProvider(*entry.extension);
                    if (!mediumProvider)
                        continue;
                    for (const auto &payload : context.GetInputs().prepared->extensions) {
                        if (!MatchesViewExtension(payload, entry.extension->GetName(), view.view.output))
                            continue;
                        auto described = mediumProvider->DescribeMedium(payload);
                        if (const auto *error = std::get_if<RendererError>(&described))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                        const auto &value = std::get<std::optional<SceneHeightFog>>(described);
                        if (!value)
                            continue;
                        if (medium)
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Multiple scene medium providers for one view"};
                        if (const auto error = ValidateSceneHeightFog(*value))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
                        medium = value;
                    }
                }
                if (medium) {
                    const auto inverseView = view.view.view.Inverse();
                    for (uint32_t i = 0; i < 16; ++i)
                        if (!std::isfinite(inverseView.v[i]))
                            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Scene medium requires an invertible view"};
                    medium->volume.lightingCacheOrigin = {inverseView.v[12], inverseView.v[13], inverseView.v[14]};
                }
                return FrameOperationComplete{};
            }

            FrameOperationResult DispatchStageContributors(RenderStage             stage,
                                                           FrameGraphBuildContext &context,
                                                           const PreparedViewData &view,
                                                           SceneBlackboard        &bb,
                                                           bool                    guardSharedAttachments,
                                                           ContributorFilter       filter = ContributorFilter::ALL)
            {
                SceneExtensionContext guarded(context, bb.color, bb.sceneDepth, bb.reactiveMask);
                FrameGraphBuildContext &targetCtx = guardSharedAttachments ? static_cast<FrameGraphBuildContext &>(guarded) : context;
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name)
                        continue;
                    auto *contributor = entry.extension->AsStageContributor();
                    if (!contributor || !HasStage(contributor->GetStageMask(), stage))
                        continue;
                    const bool isReactive = contributor->GetTemporalResponse() == SceneTemporalResponse::REACTIVE;
                    if ((filter == ContributorFilter::REACTIVE_ONLY && !isReactive) ||
                        (filter == ContributorFilter::NON_REACTIVE_ONLY && isReactive))
                        continue;
                    for (const auto &payload : context.GetInputs().prepared->extensions) {
                        if (!MatchesViewExtension(payload, contributor->GetName(), view.view.output))
                            continue;
                        if (bb.reverseDepth && (contributor->RequiresDepth() || contributor->RequiresSampledDepth()) &&
                            !contributor->SupportsReverseDepth())
                            return FrameError{FrameErrorCode::UNSUPPORTED, "Scene extension does not support reverse depth"};
                        const auto stageView = bb.MakeStageViewContext(view);
                        if (const auto r = contributor->OnBuildStage(stage, targetCtx, stageView, payload); std::holds_alternative<FrameError>(r))
                            return r;
                    }
                }
                return FrameOperationComplete{};
            }

            FrameOperationResult BuildLegacySceneExtensions(FrameGraphBuildContext &context, const PreparedViewData &view, SceneBlackboard &bb)
            {
                const SceneRenderStageContext stage{view, bb.color, bb.sceneDepth, bb.extent, bb.reactiveMask, &bb};
                SceneExtensionContext         declarations(context, bb.color, bb.sceneDepth, bb.reactiveMask);
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name || entry.extension->AsStageContributor() != nullptr)
                        continue;
                    for (const auto &payload : context.GetInputs().prepared->extensions) {
                        if (!MatchesViewExtension(payload, entry.extension->GetName(), view.view.output))
                            continue;
                        if (bb.reverseDepth && (entry.extension->RequiresDepth() || entry.extension->RequiresSampledDepth()) &&
                            !entry.extension->SupportsReverseDepth())
                            return FrameError{FrameErrorCode::UNSUPPORTED, "Scene extension does not support reverse depth"};
                        if (const auto r = entry.extension->Build(declarations, stage, payload); std::holds_alternative<FrameError>(r))
                            return r;
                    }
                }
                return FrameOperationComplete{};
            }

            FrameOperationResult MeasureSceneExtensions(FrameGraphBuildContext &context, const PreparedViewData &view, SceneBlackboard &bb)
            {
                if (!bb.hdr)
                    return FrameOperationComplete{};
                const SceneRenderStageContext legacyStage{view, bb.color, bb.sceneDepth, bb.extent, bb.reactiveMask, &bb};
                const SceneStageViewContext   stageView = bb.MakeStageViewContext(view);
                SceneExtensionContext         metering(context, bb.color, bb.sceneDepth, bb.reactiveMask, true);
                for (const auto &entry : context.GetInputs().sceneExtensions) {
                    if (entry.scene != name)
                        continue;
                    auto *contributor = entry.extension->AsStageContributor();
                    for (const auto &payload : context.GetInputs().prepared->extensions) {
                        if (!MatchesViewExtension(payload, entry.extension->GetName(), view.view.output))
                            continue;
                        const auto measured = contributor ? contributor->OnMeasureSceneColor(metering, stageView, payload)
                                                          : entry.extension->MeasureSceneColor(metering, legacyStage, payload);
                        if (std::holds_alternative<FrameError>(measured))
                            return measured;
                    }
                }
                return FrameOperationComplete{};
            }

            std::optional<FrameError> ReadViewSettings(const FrameBuildInputs &inputs,
                                                       ViewportId              output,
                                                       SceneViewSettings      &settings,
                                                       SceneEnvironmentInputs &environmentImages) const
            {
                bool settingsFound = false;
                for (const auto &input : inputs.prepared->extensions) {
                    if (input.feature != name)
                        continue;
                    if (IsSceneHighlightInput(input) || IsSceneDecalInput(input) || IsScenePostProcessInput(input))
                        continue;
                    SceneViewSettings      decodedSettings;
                    SceneEnvironmentInputs decodedImages;
                    if (const auto error = ValidateViewSettingsPayload(input, decodedSettings, decodedImages))
                        return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = error->message};
                    if (input.outputs.front() != output)
                        continue;
                    if (settingsFound)
                        return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = "Duplicate scene view settings"};
                    settings          = decodedSettings;
                    environmentImages = decodedImages;
                    settingsFound     = true;
                }
                return {};
            }

            const GlobalVariantLayout &PipelineLayout()
            {
                if (!pipelineReady) {
                    pipelineReady = (shaders.mode == ShaderResourceMode::PRODUCTS && shaders.products)
                                        ? pipelineLayout.LoadPublished(*shaders.products, &pipelineError)
                                        : pipelineLayout.Load(*shaders.sources, "aurora/config/pipeline_variants.json", &pipelineError);
                }
                return pipelineLayout;
            }

            ShaderVariant PipelineValues()
            {
                (void)PipelineLayout();
                return {};
            }

            Name                      name;
            ShaderResources           shaders;
            SceneRenderPipelineConfig config;
            std::optional<RendererInfo> preparedInfo;

            DrawBindingContext     drawBindings;
            GpuOcclusionSystem     occlusionSystem;
            ShadowAndLightingStage shadowLightingStage;
            OpaqueAndMotionStage   opaqueStage;
            DecalStage             decalStage;
            GiStage                giStage;
            TransparentStage       transparentStage;
            TsaaStage              tsaaStage;
            PostProcessStage       postProcessStage;
            HighlightStage         highlightStage;

            std::vector<std::weak_ptr<ISceneRenderExtension>> trackedContributors;
            GlobalVariantLayout                               pipelineLayout;
            bool                                              pipelineReady = false;
            std::string                                       pipelineError;
        };
    } // namespace

    std::shared_ptr<IFrameGraphFeature>
    CreateSceneRenderPipeline(Name name, ShaderResources shaders, const SceneRenderPipelineConfig &config)
    {
        return std::make_shared<SceneRenderPipelineImpl>(name, std::move(shaders), config);
    }

} // namespace sky::aurora
