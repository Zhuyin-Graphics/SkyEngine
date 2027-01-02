#include "stages/PostProcessStage.h"

#include "ToneMapPass.h"
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>

namespace sky::aurora {

    FrameOperationResult PostProcessStage::Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req)
    {
        const API backend = context.GetRendererInfo().backend;
        if (req.bloom) {
            if (const auto result = bloomRenderer.Prepare(context, shaders, req.anamorphicBloom); std::holds_alternative<FrameError>(result)) {
                return result;
            }
        }
        auto toneMap = toneMapShader;
        if (req.hdr && !toneMap.IsValid()) {
            if (shaders.mode == ShaderResourceMode::DEVELOPMENT && !shaders.sources) {
                return FrameError{.code = FrameErrorCode::INVALID_ARGUMENT, .message = "Scene feature has no shader source provider"};
            }
            const ShaderTechnique technique{.vertex   = {.relativePath = "aurora/pipeline/ToneMap.slang", .entry = "VSMain"},
                                            .fragment = {.relativePath = "aurora/pipeline/ToneMap.slang", .entry = "FSMain"}};
            const auto            compiled = CompileShaderTechnique(shaders, backend, technique);
            if (const auto *error = std::get_if<RendererError>(&compiled)) {
                return FrameError{.code = FrameErrorCode::COMPILE_FAILED, .message = error->message};
            }
            const auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            toneMap = std::get<ShaderHandle>(created);
        }
        if (req.gtao || req.ssr) {
            const ScenePostProcessRenderer::Requirements ppReq{.gtao = req.gtao, .ssr = req.ssr};
            if (const auto result = postProcessRenderer.Prepare(context, shaders, ppReq); std::holds_alternative<FrameError>(result)) {
                return result;
            }
        }
        toneMapShader = std::move(toneMap);
        return FrameOperationComplete{};
    }

    FrameOperationResult PostProcessStage::BuildGtao(FrameGraphBuildContext &context, const PreparedViewData &view, SceneBlackboard &blackboard)
    {
        if (!blackboard.hdr || !blackboard.budgets.enableGtao || !blackboard.postSettings.gtao.enabled || blackboard.sceneDepth.graph == 0) {
            return FrameOperationComplete{};
        }
        // Account for surface orientation/logicalToClip so ReconstructViewPos matches sceneDepth exactly.
        const Matrix4 clipProjection = blackboard.target.logicalToClip * blackboard.sceneToLogical *
                                       (blackboard.tsaaActive ? blackboard.jitteredProjection : blackboard.stableProjection);
        const auto out = postProcessRenderer.RenderGtao(context, blackboard.color, blackboard.sceneDepth, blackboard.extent, blackboard.hdrFormat,
                                                        clipProjection, view.view.depthMode, blackboard.postSettings.gtao);
        if (const auto *error = std::get_if<FrameError>(&out)) {
            return *error;
        }
        blackboard.color = std::get<GraphImageHandle>(out);
        return FrameOperationComplete{};
    }

    FrameOperationResult PostProcessStage::BuildPostProcessAndToneMap(FrameGraphBuildContext &context,
                                                                      const PreparedViewData &view,
                                                                      GpuOcclusionSystem     &occlusionSystem,
                                                                      SceneBlackboard        &blackboard)
    {
        if (!blackboard.hdr) {
            return FrameOperationComplete{};
        }
        if (blackboard.budgets.enableSsr && blackboard.postSettings.ssr.enabled) {
            const GraphImageHandle activeDepth =
                blackboard.tsaaActive && blackboard.stableDepth.graph != 0 ? blackboard.stableDepth : blackboard.sceneDepth;
            const auto out = postProcessRenderer.RenderSsr(context, occlusionSystem, blackboard, blackboard.color, activeDepth, blackboard.extent,
                                                           blackboard.hdrFormat, blackboard.stableViewProjection, view.view.cameraPosition,
                                                           view.view.depthMode, blackboard.postSettings.ssr);
            if (const auto *error = std::get_if<FrameError>(&out)) {
                return *error;
            }
            blackboard.color = std::get<GraphImageHandle>(out);
        }
        GraphImageHandle bloomImage{};
        if (blackboard.viewSettings.bloom.enabled && blackboard.viewSettings.bloom.intensity > 0.f) {
            const SceneBloomApplyOptions bloomOptions{
                .maxMips         = blackboard.budgets.maxBloomMips,
                .allowAnamorphic = blackboard.budgets.enableAnamorphicBloom,
                .format          = blackboard.hdrFormat,
            };
            const auto bloomed = bloomRenderer.Apply(context, blackboard.color, blackboard.extent, blackboard.viewSettings.bloom,
                                                     blackboard.frameExposure.residualExposureLog2, bloomOptions);
            if (const auto *error = std::get_if<FrameError>(&bloomed)) {
                return *error;
            }
            bloomImage = std::get<GraphImageHandle>(bloomed);
        }
        return ToneMap(context, blackboard, bloomImage);
    }

    FrameOperationResult PostProcessStage::ToneMap(FrameGraphBuildContext &context, SceneBlackboard &blackboard, GraphImageHandle bloomImage)
    {
        if (!toneMapShader.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "ToneMap program was not prepared before graph construction"};
        }
        if (!toneMapSampler.IsValid()) {
            Sampler::Descriptor desc;
            desc.minFilter = desc.magFilter = Filter::NEAREST;
            desc.mipmapMode                 = MipFilter::NEAREST;
            desc.addressModeU = desc.addressModeV = desc.addressModeW = WrapMode::CLAMP_TO_EDGE;
            const auto created                                        = context.CreateSampler(desc);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            toneMapSampler = std::get<SamplerHandle>(created);
        }
        if (!bloomSampler.IsValid()) {
            Sampler::Descriptor desc;
            desc.minFilter = desc.magFilter = Filter::LINEAR;
            desc.mipmapMode                 = MipFilter::NEAREST;
            desc.addressModeU = desc.addressModeV = desc.addressModeW = WrapMode::CLAMP_TO_EDGE;
            const auto created                                        = context.CreateSampler(desc);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            bloomSampler = std::get<SamplerHandle>(created);
        }
        const bool       hasBloom        = bloomImage.graph != 0;
        GraphImageHandle boundBloomImage = bloomImage;
        if (!hasBloom) {
            Image::Descriptor desc;
            desc.format        = blackboard.hdrFormat;
            desc.extent        = {1u, 1u, 1u};
            desc.usage         = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
            const auto created = context.CreateImage(desc);
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            boundBloomImage = std::get<GraphImageHandle>(created);
            ClearImagePass clear;
            clear.image        = boundBloomImage;
            clear.color        = {0.f, 0.f, 0.f, 0.f};
            clear.profileLabel = "scene.tonemap.bloom.fallback";
            if (const auto cleared = context.ClearImage(std::move(clear)); std::holds_alternative<FrameError>(cleared)) {
                return cleared;
            }
        }
        const auto format = blackboard.target.output.format;
        const bool srgb   = format == PixelFormat::RGBA8_SRGB || format == PixelFormat::BGRA8_SRGB;
        const bool is8Bit = format == PixelFormat::RGBA8_UNORM || format == PixelFormat::RGBA8_SRGB || format == PixelFormat::BGRA8_UNORM ||
                            format == PixelFormat::BGRA8_SRGB;
        const float bloomIntensity = hasBloom ? blackboard.viewSettings.bloom.intensity : 0.f;
        const float ditherScale    = is8Bit ? (1.f / 255.f) : 0.f;

        const shared::ToneMapParams params{static_cast<uint32_t>(blackboard.viewSettings.toneMap),
                                           {1.f / static_cast<float>(blackboard.extent.width), 1.f / static_cast<float>(blackboard.extent.height),
                                            blackboard.frameExposure.residualExposureLog2, srgb ? 0.f : 1.f},
                                           {bloomIntensity, ditherScale, 0.f, 0.f}};
        PassResourceBindings        bindings(shared::GetToneMapPassReflection());
        if (const auto result = bindings.UniformData(shared::ToneMapPassBindings::gToneMap, params); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (const auto result = bindings.Image(shared::ToneMapPassBindings::gHdrColor, blackboard.color);
            std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (const auto result = bindings.Sampler(shared::ToneMapPassBindings::gHdrSampler, toneMapSampler);
            std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (const auto result = bindings.Image(shared::ToneMapPassBindings::gBloomColor, boundBloomImage);
            std::holds_alternative<FrameError>(result)) {
            return result;
        }
        if (const auto result = bindings.Sampler(shared::ToneMapPassBindings::gBloomSampler, bloomSampler);
            std::holds_alternative<FrameError>(result)) {
            return result;
        }
        RasterDraw draw;
        draw.shader              = toneMapShader;
        draw.command.vertexCount = 3;
        draw.scissor.extent      = blackboard.extent;
        const PassResourceBindings *groups[]{&bindings};
        if (const auto result = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(result)) {
            return result;
        }
        FrameRasterPass pass;
        pass.color        = blackboard.target.color;
        pass.load         = LoadOp::DONT_CARE;
        pass.profileLabel = "scene.tonemap";
        pass.draws.push_back(std::move(draw));
        const auto res = context.Fullscreen(std::move(pass));
        if (!std::holds_alternative<FrameError>(res)) {
            blackboard.color = blackboard.target.color;
        }
        return res;
    }

    void PostProcessStage::Reset()
    {
        postProcessRenderer.Reset();
        bloomRenderer.Reset();
        toneMapShader  = {};
        toneMapSampler = {};
        bloomSampler   = {};
    }

} // namespace sky::aurora
