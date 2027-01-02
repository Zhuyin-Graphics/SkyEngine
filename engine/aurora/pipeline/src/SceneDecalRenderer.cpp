//
// Created on 2026/12/15.
//

#include "SceneDecalRenderer.h"

#include "PipelineMath.h"
#include "SceneDecalPass.h"

#include <algorithm>
#include <aurora/pipeline/SceneRenderPipeline.h>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>

namespace sky::aurora {
    namespace {
        constexpr size_t kMaxSceneDecals = 4096u;

        bool IsValidDecal(const SceneDecalDesc &d) noexcept
        {
            if (d.pattern >= SceneDecalPattern::END || !IsValidRenderTransform(d.world)) {
                return false;
            }
            for (float v : d.baseColor.v) {
                if (!std::isfinite(v) || v < 0.f || v > 1.f) {
                    return false;
                }
            }
            for (int i = 0; i < 4; ++i) {
                const float v = d.surface.v[i];
                if (!std::isfinite(v) || v < 0.f) {
                    return false;
                }
                if (i != 2 && v > 1.f) { // emissive (z) may exceed 1.0 in HDR
                    return false;
                }
            }
            Matrix4 inv;
            return InvertMatrix4(d.world, inv);
        }
    } // namespace

    bool ComputeDecalWorldToLocal(const Matrix4 &world, Matrix4 &outWorldToDecal) noexcept
    {
        if (!IsValidRenderTransform(world)) {
            return false;
        }
        return InvertMatrix4(world, outWorldToDecal);
    }

    bool EvaluateSceneDecalCpu(const SceneDecalDesc &decal, const Vector3 &worldPos, Vector4 &outColor) noexcept
    {
        Matrix4 worldToDecal;
        if (!IsValidDecal(decal) || !ComputeDecalWorldToLocal(decal.world, worldToDecal)) {
            return false;
        }
        const float lx = worldToDecal.v[0] * worldPos.x + worldToDecal.v[4] * worldPos.y + worldToDecal.v[8] * worldPos.z + worldToDecal.v[12];
        const float ly = worldToDecal.v[1] * worldPos.x + worldToDecal.v[5] * worldPos.y + worldToDecal.v[9] * worldPos.z + worldToDecal.v[13];
        const float lz = worldToDecal.v[2] * worldPos.x + worldToDecal.v[6] * worldPos.y + worldToDecal.v[10] * worldPos.z + worldToDecal.v[14];

        const float ax = std::abs(lx);
        const float ay = std::abs(ly);
        const float az = std::abs(lz);
        if (ax > 0.5f || ay > 0.5f || az > 0.5f) {
            return false;
        }

        const float verticalFade = std::clamp((0.5f - ay) * 5.f, 0.f, 1.f);
        float       patternMask  = 1.f;
        if (decal.pattern == SceneDecalPattern::ROAD_STRIPE) {
            const float u      = (lz + 0.5f) * 4.f;
            const float stripe = u - std::floor(u);
            patternMask        = stripe < 0.55f ? 1.f : 0.f;
        } else if (decal.pattern == SceneDecalPattern::RADIAL_STAIN) {
            const float r = std::sqrt(lx * lx + lz * lz) * 2.f;
            patternMask   = std::clamp(1.f - r * r, 0.f, 1.f);
        }

        const float alpha = std::clamp(decal.baseColor.w * decal.surface.w, 0.f, 1.f) * verticalFade * patternMask;
        if (alpha <= 1e-4f) {
            return false;
        }
        const float boost = 1.f + std::max(decal.surface.z, 0.f);
        outColor          = {decal.baseColor.x * boost, decal.baseColor.y * boost, decal.baseColor.z * boost, alpha};
        return true;
    }

    FrameExtensionPayload SceneDecalInput(Name feature, ViewportId output, std::span<const SceneDecalDesc> decals)
    {
        FrameExtensionPayload result;
        result.feature = feature;
        result.outputs = {output};
        auto snap      = std::make_shared<SceneDecalSnapshot>();
        snap->decals.assign(decals.begin(), decals.end());
        result.snapshot = std::move(snap);
        return result;
    }

    bool IsSceneDecalInput(const FrameExtensionPayload &input)
    {
        return CastExtensionSnapshot<SceneDecalSnapshot>(input.snapshot) != nullptr;
    }

    std::optional<RendererError> ValidateSceneDecalInput(const FrameExtensionPayload &input)
    {
        const auto invalid = [] { return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene decal input"}; };
        if (input.outputs.size() != 1 || !input.outputs.front().IsValid() || !input.resources.empty() || !input.bytes.empty()) {
            return invalid();
        }
        const auto *snap = CastExtensionSnapshot<SceneDecalSnapshot>(input.snapshot);
        if (!snap || snap->decals.size() > kMaxSceneDecals) {
            return invalid();
        }
        for (const auto &desc : snap->decals) {
            if (!IsValidDecal(desc)) {
                return invalid();
            }
        }
        return {};
    }

    std::variant<FrameError, std::vector<SceneDecalDesc>> ReadSceneDecalInput(const FrameGraphBuildContext &context, Name feature, ViewportId output)
    {
        std::vector<SceneDecalDesc> result;
        bool                        found = false;
        for (const auto &input : context.GetInputs().prepared->extensions) {
            if (input.feature != feature || !IsSceneDecalInput(input)) {
                continue;
            }
            if (const auto error = ValidateSceneDecalInput(input)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
            }
            if (input.outputs.front() != output) {
                continue;
            }
            if (found) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate scene decal inputs"};
            }
            found  = true;
            result = CastExtensionSnapshot<SceneDecalSnapshot>(input.snapshot)->decals;
        }
        return result;
    }

    FrameOperationResult SceneDecalRenderer::Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders)
    {
        if (decalShader.IsValid()) {
            return FrameOperationComplete{};
        }
        const ShaderTechnique technique{.vertex   = {.relativePath = "aurora/pipeline/Decal.slang", .entry = "VSMain"},
                                        .fragment = {.relativePath = "aurora/pipeline/Decal.slang", .entry = "FSMain"}};
        const auto            compiled = CompileShaderTechnique(shaders, context.GetRendererInfo().backend, technique);
        if (const auto *error = std::get_if<RendererError>(&compiled)) {
            return FrameError{FrameErrorCode::COMPILE_FAILED, error->message};
        }
        const auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
        if (const auto *error = std::get_if<FrameError>(&created)) {
            return *error;
        }
        decalShader = std::get<ShaderHandle>(created);
        return FrameOperationComplete{};
    }

    FrameOperationResult SceneDecalRenderer::Render(FrameGraphBuildContext         &context,
                                                    GraphImageHandle                colorTarget,
                                                    GraphImageHandle                sceneDepth,
                                                    Extent2D                        extent,
                                                    const Matrix4                  &viewProjection,
                                                    RenderDepthMode                 depthMode,
                                                    std::span<const SceneDecalDesc> decals,
                                                    float                           preExposure)
    {
        if (decals.empty()) {
            return FrameOperationComplete{};
        }
        if (decals.size() > kMaxSceneDecals) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Scene decal count exceeds supported limit"};
        }
        if (!decalShader.IsValid()) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Decal shader was not prepared before graph construction"};
        }
        Matrix4 invVp;
        if (!InvertMatrix4(viewProjection, invVp)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Decal pass requires an invertible view-projection matrix"};
        }

        std::vector<size_t> order(decals.size());
        for (size_t i = 0; i < decals.size(); ++i) {
            order[i] = i;
        }
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return decals[a].sortOrder < decals[b].sortOrder; });

        FrameRasterPass pass;
        pass.color        = colorTarget;
        pass.load         = LoadOp::LOAD;
        pass.profileLabel = "scene.decals";
        pass.draws.reserve(order.size());

        BlendState alphaBlend;
        alphaBlend.blendEn      = true;
        alphaBlend.writeMask    = 0xF;
        alphaBlend.srcColor     = BlendFactor::SRC_ALPHA;
        alphaBlend.dstColor     = BlendFactor::ONE_MINUS_SRC_ALPHA;
        alphaBlend.colorBlendOp = BlendOp::ADD;
        alphaBlend.srcAlpha     = BlendFactor::ONE;
        alphaBlend.dstAlpha     = BlendFactor::ONE_MINUS_SRC_ALPHA;
        alphaBlend.alphaBlendOp = BlendOp::ADD;

        const bool reverseZ = depthMode == RenderDepthMode::REVERSE;
        for (const size_t idx : order) {
            const auto &decal = decals[idx];
            Matrix4     worldToDecal;
            if (!ComputeDecalWorldToLocal(decal.world, worldToDecal)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Decal transform is not invertible"};
            }
            Rect2D tightScissor{};
            if (!ComputeUnitBoxScreenScissor(viewProjection, decal.world, extent, tightScissor)) {
                continue;
            }
            shared::SceneDecalParams params{};
            params.inverseViewProjection = invVp;
            params.worldToDecal          = worldToDecal;
            params.baseColor             = decal.baseColor;
            params.surface               = decal.surface;
            const float safePreExp       = (std::isfinite(preExposure) && preExposure > 0.f) ? preExposure : 1.f;
            const float safeInvPreExp    = 1.f / safePreExp;
            params.control               = {reverseZ ? 1.f : 0.f, static_cast<float>(extent.width), static_cast<float>(extent.height),
                              static_cast<float>(static_cast<uint32_t>(decal.pattern))};
            params.exposure              = {safePreExp, safeInvPreExp, 0.f, 0.f};

            PassResourceBindings bindings(shared::GetSceneDecalPassReflection());
            if (auto r = bindings.UniformData(shared::SceneDecalPassBindings::gSceneDecal, params); std::holds_alternative<FrameError>(r)) {
                return r;
            }
            if (auto r = bindings.Image(shared::SceneDecalPassBindings::gDecalSceneDepth, sceneDepth); std::holds_alternative<FrameError>(r)) {
                return r;
            }

            RasterDraw draw;
            draw.shader              = decalShader;
            draw.blend               = alphaBlend;
            draw.scissor             = tightScissor;
            draw.command.vertexCount = 3;
            const std::array<const PassResourceBindings *, 1> groups{&bindings};
            if (auto applied = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(applied)) {
                return applied;
            }
            pass.draws.push_back(std::move(draw));
        }

        if (pass.draws.empty()) {
            return FrameOperationComplete{};
        }
        return context.Raster(std::move(pass));
    }

    void SceneDecalRenderer::Reset()
    {
        decalShader = {};
    }

} // namespace sky::aurora
