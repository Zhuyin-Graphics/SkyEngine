//
// Created on 2026/12/15.
//

#include "ScenePostProcessRenderer.h"

#include "GodRaysPass.h"
#include "GtaoPass.h"
#include "SsrPass.h"

#include <algorithm>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>

namespace sky::aurora {
    namespace {
        constexpr uint32_t POST_MAGIC = 0x53505033; // "SPP3"

        struct WirePostProcess {
            uint32_t magic = POST_MAGIC;
            // GTAO
            uint32_t gtaoEnabled     = 0;
            float    gtaoRadius      = 1.5f;
            float    gtaoIntensity   = 1.0f;
            float    gtaoFalloff     = 1.0f;
            uint32_t gtaoDirections  = 4;
            uint32_t gtaoSteps       = 4;
            float    gtaoMaxScreenR  = 32.f;
            // SSR
            uint32_t ssrEnabled      = 0;
            float    ssrMaxDistance  = 80.f;
            float    ssrThickness    = 0.35f;
            float    ssrIntensity    = 0.85f;
            float    ssrRoughnessCut = 0.65f;
            uint32_t ssrMaxSteps     = 32;
            // Volumetric GodRays
            uint32_t godRaysEnabled       = 0;
            float    godRaysIntensity     = 0.85f;
            float    godRaysDensity       = 0.030f;
            float    godRaysAnisotropy    = 0.76f;
            float    godRaysMaxDistance   = 56.f;
            float    godRaysHeightFalloff = 0.12f;
            float    godRaysBaseHeight    = 0.f;
            uint32_t godRaysSteps         = 32;
            float    godRaysTintR         = 1.0f;
            float    godRaysTintG         = 0.96f;
            float    godRaysTintB         = 0.85f;
            // Filmic Color Grading
            uint32_t gradeEnabled          = 0;
            float    gradeContrast         = 1.0f;
            float    gradeSaturation       = 1.0f;
            float    gradeVibrance         = 0.0f;
            float    gradeTemperature      = 0.0f;
            float    gradeTint             = 0.0f;
            float    gradeShadowR          = 1.0f;
            float    gradeShadowG          = 1.0f;
            float    gradeShadowB          = 1.0f;
            float    gradeMidtoneR         = 1.0f;
            float    gradeMidtoneG         = 1.0f;
            float    gradeMidtoneB         = 1.0f;
            float    gradeHighlightR       = 1.0f;
            float    gradeHighlightG       = 1.0f;
            float    gradeHighlightB       = 1.0f;
            float    gradeShadowBalance    = 0.0f;
            float    gradeVignette         = 0.0f;
            float    gradeVignetteSoftness = 0.65f;
        };
        static_assert(sizeof(WirePostProcess) == 43 * sizeof(uint32_t));

        bool InvertMatrix4(const Matrix4 &m, Matrix4 &out) noexcept
        {
            const float *a = m.v;
            double       inv[16];
            inv[0] = double(a[5]) * a[10] * a[15] - double(a[5]) * a[11] * a[14] - double(a[9]) * a[6] * a[15] +
                     double(a[9]) * a[7] * a[14] + double(a[13]) * a[6] * a[11] - double(a[13]) * a[7] * a[10];
            inv[4] = -double(a[4]) * a[10] * a[15] + double(a[4]) * a[11] * a[14] + double(a[8]) * a[6] * a[15] -
                     double(a[8]) * a[7] * a[14] - double(a[12]) * a[6] * a[11] + double(a[12]) * a[7] * a[10];
            inv[8] = double(a[4]) * a[9] * a[15] - double(a[4]) * a[11] * a[13] - double(a[8]) * a[5] * a[15] +
                     double(a[8]) * a[7] * a[13] + double(a[12]) * a[5] * a[11] - double(a[12]) * a[7] * a[9];
            inv[12] = -double(a[4]) * a[9] * a[14] + double(a[4]) * a[10] * a[13] + double(a[8]) * a[5] * a[14] -
                      double(a[8]) * a[6] * a[13] - double(a[12]) * a[5] * a[10] + double(a[12]) * a[6] * a[9];
            inv[1] = -double(a[1]) * a[10] * a[15] + double(a[1]) * a[11] * a[14] + double(a[9]) * a[2] * a[15] -
                     double(a[9]) * a[3] * a[14] - double(a[13]) * a[2] * a[11] + double(a[13]) * a[3] * a[10];
            inv[5] = double(a[0]) * a[10] * a[15] - double(a[0]) * a[11] * a[14] - double(a[8]) * a[2] * a[15] +
                     double(a[8]) * a[3] * a[14] + double(a[12]) * a[2] * a[11] - double(a[12]) * a[3] * a[10];
            inv[9] = -double(a[0]) * a[9] * a[15] + double(a[0]) * a[11] * a[13] + double(a[8]) * a[1] * a[15] -
                     double(a[8]) * a[3] * a[13] - double(a[12]) * a[1] * a[11] + double(a[12]) * a[3] * a[9];
            inv[13] = double(a[0]) * a[9] * a[14] - double(a[0]) * a[10] * a[13] - double(a[8]) * a[1] * a[14] +
                      double(a[8]) * a[2] * a[13] + double(a[12]) * a[1] * a[10] - double(a[12]) * a[2] * a[9];
            inv[2] = double(a[1]) * a[6] * a[15] - double(a[1]) * a[7] * a[14] - double(a[5]) * a[2] * a[15] +
                     double(a[5]) * a[3] * a[14] + double(a[13]) * a[2] * a[7] - double(a[13]) * a[3] * a[6];
            inv[6] = -double(a[0]) * a[6] * a[15] + double(a[0]) * a[7] * a[14] + double(a[4]) * a[2] * a[15] -
                     double(a[4]) * a[3] * a[14] - double(a[12]) * a[2] * a[7] + double(a[12]) * a[3] * a[6];
            inv[10] = double(a[0]) * a[5] * a[15] - double(a[0]) * a[7] * a[13] - double(a[4]) * a[1] * a[15] +
                      double(a[4]) * a[3] * a[13] + double(a[12]) * a[1] * a[7] - double(a[12]) * a[3] * a[5];
            inv[14] = -double(a[0]) * a[5] * a[14] + double(a[0]) * a[6] * a[13] + double(a[4]) * a[1] * a[14] -
                      double(a[4]) * a[2] * a[13] - double(a[12]) * a[1] * a[6] + double(a[12]) * a[2] * a[5];
            inv[3] = -double(a[1]) * a[6] * a[11] + double(a[1]) * a[7] * a[10] + double(a[5]) * a[2] * a[11] -
                     double(a[5]) * a[3] * a[10] - double(a[9]) * a[2] * a[7] + double(a[9]) * a[3] * a[6];
            inv[7] = double(a[0]) * a[6] * a[11] - double(a[0]) * a[7] * a[10] - double(a[4]) * a[2] * a[11] +
                     double(a[4]) * a[3] * a[10] + double(a[8]) * a[2] * a[7] - double(a[8]) * a[3] * a[6];
            inv[11] = -double(a[0]) * a[5] * a[11] + double(a[0]) * a[7] * a[9] + double(a[4]) * a[1] * a[11] -
                      double(a[4]) * a[3] * a[9] - double(a[8]) * a[1] * a[7] + double(a[8]) * a[3] * a[5];
            inv[15] = double(a[0]) * a[5] * a[10] - double(a[0]) * a[6] * a[9] - double(a[4]) * a[1] * a[10] +
                      double(a[4]) * a[2] * a[9] + double(a[8]) * a[1] * a[6] - double(a[8]) * a[2] * a[5];

            const double det = double(a[0]) * inv[0] + double(a[1]) * inv[4] + double(a[2]) * inv[8] + double(a[3]) * inv[12];
            if (!std::isfinite(det) || std::abs(det) <= 1e-12) {
                return false;
            }
            const double invDet = 1.0 / det;
            for (int i = 0; i < 16; ++i) {
                const float v = static_cast<float>(inv[i] * invDet);
                if (!std::isfinite(v)) {
                    return false;
                }
                out.v[i] = v;
            }
            return true;
        }

        Vector3 UnprojectCpu(const Matrix4 &invMat, float u, float v, float depth) noexcept
        {
            const float ndcX = u * 2.f - 1.f;
            const float ndcY = 1.f - v * 2.f;
            const float x    = invMat.v[0] * ndcX + invMat.v[4] * ndcY + invMat.v[8] * depth + invMat.v[12];
            const float y    = invMat.v[1] * ndcX + invMat.v[5] * ndcY + invMat.v[9] * depth + invMat.v[13];
            const float z    = invMat.v[2] * ndcX + invMat.v[6] * ndcY + invMat.v[10] * depth + invMat.v[14];
            const float w    = invMat.v[3] * ndcX + invMat.v[7] * ndcY + invMat.v[11] * depth + invMat.v[15];
            const float invW = 1.f / std::max(std::abs(w), 1e-5f);
            return {x * invW, y * invW, z * invW};
        }

        FrameOperationResult CompileRaster(FrameFeaturePrepareContext &context,
                                           const ShaderResources      &shaders,
                                           API                         backend,
                                           const char                 *path,
                                           const char                 *fragmentEntry,
                                           ShaderPtr                  &out)
        {
            if (out) {
                return FrameOperationComplete{};
            }
            const ShaderTechnique technique{.vertex   = {.relativePath = path, .entry = "VSMain"},
                                            .fragment = {.relativePath = path, .entry = fragmentEntry}};
            const auto            compiled = CompileShaderTechnique(shaders, backend, technique);
            if (const auto *error = std::get_if<RendererError>(&compiled)) {
                return FrameError{FrameErrorCode::COMPILE_FAILED, error->message};
            }
            const auto created = context.CreateShader(std::get<RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<FrameError>(&created)) {
                return *error;
            }
            out = std::get<ShaderPtr>(created);
            return FrameOperationComplete{};
        }
        ScenePostProcessSettings UnpackWirePostProcess(const WirePostProcess &wire) noexcept
        {
            ScenePostProcessSettings settings;
            settings.gtao = {wire.gtaoEnabled != 0u, wire.gtaoRadius, wire.gtaoIntensity, wire.gtaoFalloff,
                             wire.gtaoDirections,    wire.gtaoSteps,  wire.gtaoMaxScreenR};
            settings.ssr = {wire.ssrEnabled != 0u, wire.ssrMaxDistance, wire.ssrThickness, wire.ssrIntensity, wire.ssrRoughnessCut, wire.ssrMaxSteps};
            settings.godRays      = {wire.godRaysEnabled != 0u, wire.godRaysIntensity,   wire.godRaysDensity,
                                     wire.godRaysAnisotropy,    wire.godRaysMaxDistance, wire.godRaysHeightFalloff,
                                     wire.godRaysBaseHeight,    wire.godRaysSteps,       {wire.godRaysTintR, wire.godRaysTintG, wire.godRaysTintB}};
            settings.colorGrading = {wire.gradeEnabled != 0u,
                                     wire.gradeContrast,
                                     wire.gradeSaturation,
                                     wire.gradeVibrance,
                                     wire.gradeTemperature,
                                     wire.gradeTint,
                                     {wire.gradeShadowR, wire.gradeShadowG, wire.gradeShadowB},
                                     {wire.gradeMidtoneR, wire.gradeMidtoneG, wire.gradeMidtoneB},
                                     {wire.gradeHighlightR, wire.gradeHighlightG, wire.gradeHighlightB},
                                     wire.gradeShadowBalance,
                                     wire.gradeVignette,
                                     wire.gradeVignetteSoftness};
            return settings;
        }
    } // namespace

    std::optional<RendererError> ValidateScenePostProcessSettings(const ScenePostProcessSettings &s)
    {
        const auto invalid = [](const char *msg) { return RendererError{RendererErrorCode::INVALID_ARGUMENT, msg}; };
        if (!std::isfinite(s.gtao.radius) || s.gtao.radius <= 0.f || !std::isfinite(s.gtao.intensity) || s.gtao.intensity < 0.f ||
            !std::isfinite(s.gtao.falloff) || s.gtao.falloff <= 0.f || s.gtao.directions == 0 || s.gtao.directions > 8 || s.gtao.steps == 0 ||
            s.gtao.steps > 8 || !std::isfinite(s.gtao.maxScreenRadius) || s.gtao.maxScreenRadius < 4.f) {
            return invalid("Invalid GTAO post-process settings");
        }
        if (!std::isfinite(s.ssr.maxDistance) || s.ssr.maxDistance <= 0.f || !std::isfinite(s.ssr.thickness) || s.ssr.thickness <= 0.f ||
            !std::isfinite(s.ssr.intensity) || s.ssr.intensity < 0.f || s.ssr.intensity > 1.f || !std::isfinite(s.ssr.roughnessCutoff) ||
            s.ssr.roughnessCutoff < 0.f || s.ssr.roughnessCutoff > 1.f || s.ssr.maxSteps < 4 || s.ssr.maxSteps > 64) {
            return invalid("Invalid SSR post-process settings");
        }
        const auto &gr = s.godRays;
        if (!std::isfinite(gr.intensity) || gr.intensity < 0.f || gr.intensity > 16.f || !std::isfinite(gr.density) || gr.density < 0.f ||
            gr.density > 2.f || !std::isfinite(gr.anisotropy) || gr.anisotropy < 0.f || gr.anisotropy >= 0.99f || !std::isfinite(gr.maxDistance) ||
            gr.maxDistance < 1.f || !std::isfinite(gr.heightFalloff) || gr.heightFalloff < 0.f || !std::isfinite(gr.baseHeight) || gr.steps < 8 ||
            gr.steps > 64 || !std::isfinite(gr.tint.x) || gr.tint.x < 0.f || !std::isfinite(gr.tint.y) || gr.tint.y < 0.f ||
            !std::isfinite(gr.tint.z) || gr.tint.z < 0.f) {
            return invalid("Invalid GodRays post-process settings");
        }
        const auto &cg        = s.colorGrading;
        const auto  validTint = [](const Vector3 &v) {
            return std::isfinite(v.x) && v.x >= 0.f && v.x <= 4.f && std::isfinite(v.y) && v.y >= 0.f && v.y <= 4.f && std::isfinite(v.z) &&
                   v.z >= 0.f && v.z <= 4.f;
        };
        if (!std::isfinite(cg.contrast) || cg.contrast < 0.5f || cg.contrast > 2.f || !std::isfinite(cg.saturation) || cg.saturation < 0.f ||
            cg.saturation > 2.f || !std::isfinite(cg.vibrance) || cg.vibrance < -1.f || cg.vibrance > 1.f || !std::isfinite(cg.temperature) ||
            cg.temperature < -1.f || cg.temperature > 1.f || !std::isfinite(cg.tint) || cg.tint < -1.f || cg.tint > 1.f ||
            !validTint(cg.shadowTint) || !validTint(cg.midtoneTint) || !validTint(cg.highlightTint) || !std::isfinite(cg.shadowBalance) ||
            cg.shadowBalance < -0.5f || cg.shadowBalance > 0.5f || !std::isfinite(cg.vignette) || cg.vignette < 0.f || cg.vignette > 1.f ||
            !std::isfinite(cg.vignetteSoftness) || cg.vignetteSoftness < 0.1f || cg.vignetteSoftness > 1.f) {
            return invalid("Invalid ColorGrading post-process settings");
        }
        return {};
    }

    FrameExtensionPayload ScenePostProcessInput(Name feature, ViewportId output, const ScenePostProcessSettings &s)
    {
        FrameExtensionPayload payload;
        payload.feature = feature;
        payload.outputs = {output};
        const WirePostProcess wire{
            .magic                 = POST_MAGIC,
            .gtaoEnabled           = s.gtao.enabled ? 1u : 0u,
            .gtaoRadius            = s.gtao.radius,
            .gtaoIntensity         = s.gtao.intensity,
            .gtaoFalloff           = s.gtao.falloff,
            .gtaoDirections        = s.gtao.directions,
            .gtaoSteps             = s.gtao.steps,
            .gtaoMaxScreenR        = s.gtao.maxScreenRadius,
            .ssrEnabled            = s.ssr.enabled ? 1u : 0u,
            .ssrMaxDistance        = s.ssr.maxDistance,
            .ssrThickness          = s.ssr.thickness,
            .ssrIntensity          = s.ssr.intensity,
            .ssrRoughnessCut       = s.ssr.roughnessCutoff,
            .ssrMaxSteps           = s.ssr.maxSteps,
            .godRaysEnabled        = s.godRays.enabled ? 1u : 0u,
            .godRaysIntensity      = s.godRays.intensity,
            .godRaysDensity        = s.godRays.density,
            .godRaysAnisotropy     = s.godRays.anisotropy,
            .godRaysMaxDistance    = s.godRays.maxDistance,
            .godRaysHeightFalloff  = s.godRays.heightFalloff,
            .godRaysBaseHeight     = s.godRays.baseHeight,
            .godRaysSteps          = s.godRays.steps,
            .godRaysTintR          = s.godRays.tint.x,
            .godRaysTintG          = s.godRays.tint.y,
            .godRaysTintB          = s.godRays.tint.z,
            .gradeEnabled          = s.colorGrading.enabled ? 1u : 0u,
            .gradeContrast         = s.colorGrading.contrast,
            .gradeSaturation       = s.colorGrading.saturation,
            .gradeVibrance         = s.colorGrading.vibrance,
            .gradeTemperature      = s.colorGrading.temperature,
            .gradeTint             = s.colorGrading.tint,
            .gradeShadowR          = s.colorGrading.shadowTint.x,
            .gradeShadowG          = s.colorGrading.shadowTint.y,
            .gradeShadowB          = s.colorGrading.shadowTint.z,
            .gradeMidtoneR         = s.colorGrading.midtoneTint.x,
            .gradeMidtoneG         = s.colorGrading.midtoneTint.y,
            .gradeMidtoneB         = s.colorGrading.midtoneTint.z,
            .gradeHighlightR       = s.colorGrading.highlightTint.x,
            .gradeHighlightG       = s.colorGrading.highlightTint.y,
            .gradeHighlightB       = s.colorGrading.highlightTint.z,
            .gradeShadowBalance    = s.colorGrading.shadowBalance,
            .gradeVignette         = s.colorGrading.vignette,
            .gradeVignetteSoftness = s.colorGrading.vignetteSoftness,
        };
        payload.bytes.resize(sizeof(wire));
        std::memcpy(payload.bytes.data(), &wire, sizeof(wire));
        return payload;
    }

    bool IsScenePostProcessInput(const FrameExtensionPayload &input)
    {
        uint32_t magic = 0;
        if (input.bytes.size() >= sizeof(magic)) {
            std::memcpy(&magic, input.bytes.data(), sizeof(magic));
        }
        return magic == POST_MAGIC;
    }

    std::optional<RendererError> ValidateScenePostProcessInput(const FrameExtensionPayload &input)
    {
        const auto invalid = [] { return RendererError{RendererErrorCode::INVALID_ARGUMENT, "Invalid scene post-process input"}; };
        if (input.outputs.size() != 1 || !input.outputs.front().IsValid() || !input.resources.empty() ||
            input.bytes.size() != sizeof(WirePostProcess)) {
            return invalid();
        }
        WirePostProcess wire;
        std::memcpy(&wire, input.bytes.data(), sizeof(wire));
        if (wire.magic != POST_MAGIC || wire.gtaoEnabled > 1u || wire.ssrEnabled > 1u || wire.godRaysEnabled > 1u || wire.gradeEnabled > 1u) {
            return invalid();
        }
        return ValidateScenePostProcessSettings(UnpackWirePostProcess(wire));
    }

    std::variant<FrameError, ScenePostProcessSettings>
    ReadScenePostProcessInput(const FrameGraphBuildContext &context, Name feature, ViewportId output)
    {
        ScenePostProcessSettings result;
        bool                     found = false;
        for (const auto &input : context.GetInputs().prepared->extensions) {
            if (input.feature != feature || !IsScenePostProcessInput(input)) {
                continue;
            }
            if (const auto error = ValidateScenePostProcessInput(input)) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, error->message};
            }
            if (input.outputs.front() != output) {
                continue;
            }
            if (found) {
                return FrameError{FrameErrorCode::INVALID_ARGUMENT, "Duplicate scene post-process inputs"};
            }
            found = true;
            WirePostProcess wire;
            std::memcpy(&wire, input.bytes.data(), sizeof(wire));
            result = UnpackWirePostProcess(wire);
        }
        return result;
    }

    void ScenePostProcessRenderer::AccumulateRequirements(const FrameExtensionPayload &payload, Requirements &req)
    {
        if (payload.bytes.size() != sizeof(WirePostProcess)) {
            return;
        }
        WirePostProcess wire;
        std::memcpy(&wire, payload.bytes.data(), sizeof(wire));
        req.gtao |= wire.gtaoEnabled != 0u;
        req.ssr |= wire.ssrEnabled != 0u;
        req.godRays |= wire.godRaysEnabled != 0u;
    }

    float EvaluateGtaoHorizonCpu(std::span<const float>   depthBuffer,
                                 Extent2D                 extent,
                                 uint32_t                 px,
                                 uint32_t                 py,
                                 const Matrix4           &inverseProjection,
                                 bool                     reverseZ,
                                 const SceneGtaoSettings &settings) noexcept
    {
        if (extent.width == 0 || extent.height == 0 || px >= extent.width || py >= extent.height ||
            depthBuffer.size() < static_cast<size_t>(extent.width) * extent.height) {
            return 1.f;
        }
        const float skyDepth = reverseZ ? 0.f : 1.f;
        const float depth    = depthBuffer[static_cast<size_t>(py) * extent.width + px];
        if (std::abs(depth - skyDepth) < 1e-6f) {
            return 1.f;
        }
        const float   invW      = 1.f / static_cast<float>(extent.width);
        const float   invH      = 1.f / static_cast<float>(extent.height);
        const Vector3 centerPos = UnprojectCpu(inverseProjection, (static_cast<float>(px) + 0.5f) * invW, (static_cast<float>(py) + 0.5f) * invH, depth);
        Vector3       viewDir   = -centerPos;
        const float   vLen      = std::sqrt(viewDir.x * viewDir.x + viewDir.y * viewDir.y + viewDir.z * viewDir.z);
        if (vLen <= 1e-5f) {
            return 1.f;
        }
        viewDir = viewDir * (1.f / vLen);

        const float    radius       = std::max(settings.radius, 0.05f);
        const float    falloff      = std::max(settings.falloff, 0.1f);
        const float    projScale    = static_cast<float>(extent.height) * 0.5f / std::max(std::abs(centerPos.z), 0.1f);
        const float    screenRadius = std::clamp(radius * projScale, 2.f, std::max(settings.maxScreenRadius, 4.f));
        const uint32_t dirs         = std::clamp(settings.directions, 1u, 8u);
        const uint32_t steps        = std::clamp(settings.steps, 1u, 8u);
        constexpr float kPi         = 3.14159265359f;

        float visSum = 0.f;
        for (uint32_t d = 0; d < dirs; ++d) {
            const float phi     = (static_cast<float>(d) / static_cast<float>(dirs)) * kPi;
            const float dx      = std::cos(phi);
            const float dy      = std::sin(phi);
            float       maxHPos = -1.f;
            float       maxHNeg = -1.f;
            for (uint32_t s = 1; s <= steps; ++s) {
                const float stepPx = (static_cast<float>(s) / static_cast<float>(steps)) * screenRadius;
                for (int side : {-1, 1}) {
                    const float sx = std::clamp(static_cast<float>(px) + dx * stepPx * static_cast<float>(side), 0.f,
                                                static_cast<float>(extent.width - 1));
                    const float sy = std::clamp(static_cast<float>(py) + dy * stepPx * static_cast<float>(side), 0.f,
                                                static_cast<float>(extent.height - 1));
                    const float sDepth = depthBuffer[static_cast<size_t>(static_cast<uint32_t>(sy)) * extent.width + static_cast<uint32_t>(sx)];
                    if (std::abs(sDepth - skyDepth) < 1e-6f) {
                        continue;
                    }
                    const Vector3 sPos  = UnprojectCpu(inverseProjection, (sx + 0.5f) * invW, (sy + 0.5f) * invH, sDepth);
                    const Vector3 delta = sPos - centerPos;
                    const float   dist  = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
                    if (dist <= 1e-4f) {
                        continue;
                    }
                    const float hCos   = (delta.x * viewDir.x + delta.y * viewDir.y + delta.z * viewDir.z) / dist;
                    const float weight = std::clamp(1.f - std::pow(dist / radius, falloff), 0.f, 1.f);
                    const float adjCos = -1.f + (hCos + 1.f) * weight;
                    if (side > 0)
                        maxHPos = std::max(maxHPos, adjCos);
                    else
                        maxHNeg = std::max(maxHNeg, adjCos);
                }
            }
            const float h1 = std::acos(std::clamp(maxHPos, -1.f, 1.f));
            const float h2 = std::acos(std::clamp(maxHNeg, -1.f, 1.f));
            const float s1 = std::sin(h1);
            const float s2 = std::sin(h2);
            visSum += std::clamp(0.5f * (s1 * s1 + s2 * s2), 0.f, 1.f);
        }
        const float ao = std::clamp(visSum / static_cast<float>(dirs), 0.f, 1.f);
        return std::pow(ao, std::max(settings.intensity, 0.f));
    }

    bool TraceHiZSsrCpu(const HiZPyramidCpu    &hiZ,
                        const Vector3          &originWorld,
                        const Vector3          &reflectDirWorld,
                        const Matrix4          &viewProjection,
                        const SceneSsrSettings &settings,
                        float                  &outHitU,
                        float                  &outHitV,
                        float                  &outHitT) noexcept
    {
        if (hiZ.mips.empty() || hiZ.baseWidth == 0 || hiZ.baseHeight == 0) {
            return false;
        }
        const auto project = [&viewProjection](const Vector3 &p, Vector3 &outScreen) -> bool {
            const float cx = viewProjection.v[0] * p.x + viewProjection.v[4] * p.y + viewProjection.v[8] * p.z + viewProjection.v[12];
            const float cy = viewProjection.v[1] * p.x + viewProjection.v[5] * p.y + viewProjection.v[9] * p.z + viewProjection.v[13];
            const float cz = viewProjection.v[2] * p.x + viewProjection.v[6] * p.y + viewProjection.v[10] * p.z + viewProjection.v[14];
            const float cw = viewProjection.v[3] * p.x + viewProjection.v[7] * p.y + viewProjection.v[11] * p.z + viewProjection.v[15];
            if (!std::isfinite(cw) || cw <= 1e-5f) {
                return false;
            }
            const float invW = 1.f / cw;
            outScreen        = {cx * invW * 0.5f + 0.5f, -cy * invW * 0.5f + 0.5f, cz * invW};
            return true;
        };

        Vector3 rayStart, rayEnd;
        if (!project(originWorld, rayStart) || !project(originWorld + reflectDirWorld * std::max(settings.maxDistance, 1.f), rayEnd)) {
            return false;
        }
        const Vector3  rayDelta = rayEnd - rayStart;
        const uint32_t maxSteps = std::clamp(settings.maxSteps, 4u, 64u);
        const uint32_t maxMip   = static_cast<uint32_t>(hiZ.mips.size() - 1);
        const float    skyDepth = hiZ.reverseZ ? 0.f : 1.f;
        const float    tol      = std::max(settings.thickness, 0.01f) * 0.02f + 0.002f;

        float mip = static_cast<float>(std::min<uint32_t>(2u, maxMip));
        float t   = 1.f / static_cast<float>(maxSteps);
        for (uint32_t i = 0; i < maxSteps && t <= 1.f; ++i) {
            const Vector3 p = rayStart + rayDelta * t;
            if (p.x < 0.f || p.x > 1.f || p.y < 0.f || p.y > 1.f || p.z < 0.f || p.z > 1.f) {
                return false;
            }
            const uint32_t mipIdx = std::min<uint32_t>(static_cast<uint32_t>(mip), maxMip);
            const auto    &ext    = hiZ.extents[mipIdx];
            const uint32_t tx     = std::min<uint32_t>(static_cast<uint32_t>(p.x * static_cast<float>(ext.width)), ext.width - 1u);
            const uint32_t ty     = std::min<uint32_t>(static_cast<uint32_t>(p.y * static_cast<float>(ext.height)), ext.height - 1u);
            const float    hiZD   = hiZ.mips[mipIdx][static_cast<size_t>(ty) * ext.width + tx];
            const bool     behind = hiZ.reverseZ ? (p.z < hiZD) : (p.z > hiZD);
            if (behind) {
                if (mip <= 0.5f) {
                    if (std::abs(hiZD - p.z) <= tol && std::abs(hiZD - skyDepth) > 1e-5f) {
                        outHitU = p.x;
                        outHitV = p.y;
                        outHitT = t;
                        return true;
                    }
                    t += 1.f / static_cast<float>(maxSteps);
                } else {
                    mip = std::max(mip - 1.f, 0.f);
                }
            } else {
                t += std::exp2(mip) / static_cast<float>(maxSteps);
                mip = std::min(mip + 0.5f, static_cast<float>(maxMip));
            }
        }
        return false;
    }

    FrameOperationResult
    ScenePostProcessRenderer::Prepare(FrameFeaturePrepareContext &context, const ShaderResources &shaders, const Requirements &req)
    {
        const API backend = context.GetRendererInfo().backend;
        if (req.gtao) {
            if (const auto r = CompileRaster(context, shaders, backend, "aurora/pipeline/Gtao.slang", "FSGtao", gtaoShader);
                std::holds_alternative<FrameError>(r))
                return r;
            if (const auto r = CompileRaster(context, shaders, backend, "aurora/pipeline/Gtao.slang", "FSComposite", gtaoCompositeShader);
                std::holds_alternative<FrameError>(r))
                return r;
        }
        if (req.ssr) {
            if (const auto r = occlusionCuller.Prepare(context, shaders); std::holds_alternative<FrameError>(r))
                return r;
            if (const auto r = CompileRaster(context, shaders, backend, "aurora/pipeline/Ssr.slang", "FSSsr", ssrShader);
                std::holds_alternative<FrameError>(r))
                return r;
        }
        if (req.godRays) {
            if (const auto r = CompileRaster(context, shaders, backend, "aurora/pipeline/GodRays.slang", "FSGodRays", godRaysShader);
                std::holds_alternative<FrameError>(r))
                return r;
            if (const auto r = CompileRaster(context, shaders, backend, "aurora/pipeline/GodRays.slang", "FSComposite", godRaysCompositeShader);
                std::holds_alternative<FrameError>(r))
                return r;
        }
        return FrameOperationComplete{};
    }

    FrameOperationResult ScenePostProcessRenderer::EnsureSamplers(FrameGraphBuildContext &context)
    {
        if (!nearestClampSampler) {
            Sampler::Descriptor desc;
            desc.minFilter    = Filter::NEAREST;
            desc.magFilter    = Filter::NEAREST;
            desc.mipmapMode   = MipFilter::NEAREST;
            desc.addressModeU = WrapMode::CLAMP_TO_EDGE;
            desc.addressModeV = WrapMode::CLAMP_TO_EDGE;
            desc.addressModeW = WrapMode::CLAMP_TO_EDGE;
            auto s            = context.CreateSampler(desc);
            if (const auto *err = std::get_if<FrameError>(&s))
                return *err;
            nearestClampSampler = std::get<SamplerPtr>(std::move(s));
        }
        return FrameOperationComplete{};
    }

    std::variant<FrameError, GraphImageHandle> ScenePostProcessRenderer::RenderGtao(FrameGraphBuildContext  &context,
                                                                                    GraphImageHandle         colorTarget,
                                                                                    GraphImageHandle         sceneDepth,
                                                                                    Extent2D                 extent,
                                                                                    const Matrix4           &projection,
                                                                                    RenderDepthMode          depthMode,
                                                                                    const SceneGtaoSettings &settings,
                                                                                    float                    framePhase,
                                                                                    const Vector4           &sunContactView)
    {
        if (!settings.enabled) {
            return colorTarget;
        }
        if (const auto r = EnsureSamplers(context); std::holds_alternative<FrameError>(r)) {
            return std::get<FrameError>(r);
        }
        if (!gtaoShader || !gtaoCompositeShader) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GTAO shaders were not prepared"};
        }
        Matrix4 invProj;
        if (!InvertMatrix4(projection, invProj)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GTAO requires an invertible projection matrix"};
        }
        const bool reverseZ = depthMode == RenderDepthMode::REVERSE;

        Image::Descriptor aoDesc;
        aoDesc.format    = PixelFormat::RGBA16_SFLOAT;
        aoDesc.extent    = {extent.width, extent.height, 1};
        aoDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        const auto aoImg = context.CreateImage(aoDesc);
        if (const auto *err = std::get_if<FrameError>(&aoImg))
            return *err;

        shared::GtaoParams params{};
        params.projection        = projection;
        params.inverseProjection = invProj;
        params.viewport = {static_cast<float>(extent.width), static_cast<float>(extent.height), 1.f / static_cast<float>(std::max(1u, extent.width)),
                           1.f / static_cast<float>(std::max(1u, extent.height))};
        params.params   = {settings.radius, settings.intensity, settings.falloff, reverseZ ? 1.f : 0.f};
        params.sampling = {static_cast<float>(settings.directions), static_cast<float>(settings.steps), settings.maxScreenRadius, framePhase};
        params.sunContact = sunContactView;

        {
            PassResourceBindings bindings(shared::GetGtaoPassReflection());
            if (const auto r = bindings.UniformData(shared::GtaoPassBindings::gGtao, params); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GtaoPassBindings::gGtaoDepth, sceneDepth); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            FrameRasterPass pass;
            pass.color        = std::get<GraphImageHandle>(aoImg);
            pass.load         = LoadOp::CLEAR;
            pass.profileLabel = "scene.gtao";
            RasterDraw draw;
            draw.shader              = gtaoShader;
            draw.scissor             = {.offset = {0, 0}, .extent = extent};
            draw.command.vertexCount = 3;
            const std::array<const PassResourceBindings *, 1> groups{&bindings};
            if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            pass.draws.push_back(std::move(draw));
            if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
        }
        {
            PassResourceBindings bindings(shared::GetGtaoPassReflection());
            if (const auto r = bindings.UniformData(shared::GtaoPassBindings::gGtao, params); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GtaoPassBindings::gGtaoAo, std::get<GraphImageHandle>(aoImg));
                std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            FrameRasterPass pass;
            pass.color        = colorTarget;
            pass.load         = LoadOp::LOAD;
            pass.profileLabel = "scene.gtao.composite";
            RasterDraw draw;
            draw.shader              = gtaoCompositeShader;
            draw.scissor             = {.offset = {0, 0}, .extent = extent};
            draw.command.vertexCount = 3;
            // Multiplicative in-place composite avoids allocating an extra full-resolution HDR transient target.
            draw.blend = {
                .blendEn      = true,
                .writeMask    = 0x7,
                .srcColor     = BlendFactor::ZERO,
                .dstColor     = BlendFactor::SRC_COLOR,
                .srcAlpha     = BlendFactor::ZERO,
                .dstAlpha     = BlendFactor::ONE,
                .colorBlendOp = BlendOp::ADD,
                .alphaBlendOp = BlendOp::ADD,
            };
            const std::array<const PassResourceBindings *, 1> groups{&bindings};
            if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            pass.draws.push_back(std::move(draw));
            if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
        }
        return colorTarget;
    }

    std::variant<FrameError, GraphImageHandle> ScenePostProcessRenderer::RenderSsr(FrameGraphBuildContext &context,
                                                                                   GraphImageHandle        colorTarget,
                                                                                   GraphImageHandle        sceneDepth,
                                                                                   Extent2D                extent,
                                                                                   PixelFormat             hdrFormat,
                                                                                   const Matrix4          &viewProjection,
                                                                                   const Vector3          &cameraPosition,
                                                                                   RenderDepthMode         depthMode,
                                                                                   const SceneSsrSettings &settings)
    {
        if (!settings.enabled) {
            return colorTarget;
        }
        if (const auto r = EnsureSamplers(context); std::holds_alternative<FrameError>(r)) {
            return std::get<FrameError>(r);
        }
        if (!ssrShader) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "SSR shader was not prepared"};
        }
        Matrix4 invVp;
        if (!InvertMatrix4(viewProjection, invVp)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "SSR requires an invertible view-projection matrix"};
        }
        const bool reverseZ = depthMode == RenderDepthMode::REVERSE;
        const auto hiZ      = occlusionCuller.BuildHiZPyramid(context, sceneDepth, extent, depthMode);
        if (const auto *err = std::get_if<FrameError>(&hiZ))
            return *err;
        const auto &hiZRes = std::get<HiZPyramidResult>(hiZ);

        Image::Descriptor outDesc;
        outDesc.format    = hdrFormat;
        outDesc.extent    = {extent.width, extent.height, 1};
        outDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        const auto outImg = context.CreateImage(outDesc);
        if (const auto *err = std::get_if<FrameError>(&outImg))
            return *err;

        shared::SsrParams params{};
        params.viewProjection        = viewProjection;
        params.inverseViewProjection = invVp;
        params.cameraPosition        = {cameraPosition.x, cameraPosition.y, cameraPosition.z, reverseZ ? 1.f : 0.f};
        params.viewport              = {static_cast<float>(extent.width), static_cast<float>(extent.height), static_cast<float>(hiZRes.mipCount),
                                        static_cast<float>(settings.maxSteps)};
        params.tuning                = {settings.maxDistance, settings.thickness, settings.intensity, settings.roughnessCutoff};

        PassResourceBindings bindings(shared::GetSsrPassReflection());
        if (const auto r = bindings.UniformData(shared::SsrPassBindings::gSsr, params); std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);
        if (const auto r = bindings.Image(shared::SsrPassBindings::gSsrColor, colorTarget); std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);
        if (const auto r = bindings.Image(shared::SsrPassBindings::gSsrHiZ, hiZRes.image,
                                          RasterImageView{.type = ImageViewType::VIEW_2D, .baseMip = 0, .mipCount = hiZRes.mipCount});
            std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);
        if (const auto r = bindings.Sampler(shared::SsrPassBindings::gSsrSampler, nearestClampSampler); std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);

        FrameRasterPass pass;
        pass.color        = std::get<GraphImageHandle>(outImg);
        pass.load         = LoadOp::CLEAR;
        pass.profileLabel = "scene.ssr";
        RasterDraw draw;
        draw.shader              = ssrShader;
        draw.scissor             = {.offset = {0, 0}, .extent = extent};
        draw.command.vertexCount = 3;
        const std::array<const PassResourceBindings *, 1> groups{&bindings};
        if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);
        pass.draws.push_back(std::move(draw));
        if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r))
            return std::get<FrameError>(r);
        return std::get<GraphImageHandle>(outImg);
    }

    std::variant<FrameError, GraphImageHandle> ScenePostProcessRenderer::RenderGodRays(FrameGraphBuildContext     &context,
                                                                                       GraphImageHandle            colorTarget,
                                                                                       GraphImageHandle            sceneDepth,
                                                                                       Extent2D                    extent,
                                                                                       const Matrix4              &viewProjection,
                                                                                       const Vector3              &cameraPosition,
                                                                                       RenderDepthMode             depthMode,
                                                                                       const SceneGodRaysSettings &gr,
                                                                                       const GodRaysLightingInput &godRaysLighting)
    {
        if (!gr.enabled || !godRaysLighting.valid || godRaysLighting.sunIntensity <= 0.f || godRaysLighting.shadowMap.graph == 0) {
            return colorTarget;
        }
        if (const auto r = EnsureSamplers(context); std::holds_alternative<FrameError>(r)) {
            return std::get<FrameError>(r);
        }
        if (!godRaysShader || !godRaysCompositeShader) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GodRays shaders were not prepared"};
        }
        Matrix4 invVp;
        if (!InvertMatrix4(viewProjection, invVp)) {
            return FrameError{FrameErrorCode::INVALID_ARGUMENT, "GodRays requires an invertible view-projection matrix"};
        }
        const bool     reverseZ = depthMode == RenderDepthMode::REVERSE;
        const Extent2D halfExtent{std::max(1u, (extent.width + 1u) / 2u), std::max(1u, (extent.height + 1u) / 2u)};

        Image::Descriptor shaftsDesc;
        shaftsDesc.format    = PixelFormat::RGBA16_SFLOAT;
        shaftsDesc.extent    = {halfExtent.width, halfExtent.height, 1};
        shaftsDesc.usage     = ImageUsageFlagBit::RENDER_TARGET | ImageUsageFlagBit::SAMPLED;
        const auto shaftsImg = context.CreateImage(shaftsDesc);
        if (const auto *err = std::get_if<FrameError>(&shaftsImg))
            return *err;

        shared::GodRaysParams params{};
        params.inverseViewProjection = invVp;
        params.shadowViewProjection0 = RenderIdentityMatrix();
        params.shadowViewProjection1 = RenderIdentityMatrix();
        params.shadowViewProjection2 = RenderIdentityMatrix();
        params.shadowViewProjection3 = RenderIdentityMatrix();
        params.shadowCascadeSplits   = {25.f, 80.f, 250.f, 600.f};
        params.shadowCameraForward   = {0.f, 0.f, -1.f, 600.f};
        const float clipYSign        = godRaysLighting.backend == API::VULKAN ? 1.f : -1.f;
        params.shadowControl         = {clipYSign, 4.f, 0.15f, 0.f};
        if (godRaysLighting.shadowPlan) {
            const auto &csm              = *godRaysLighting.shadowPlan;
            params.shadowViewProjection0 = csm.cascades[0].projection;
            params.shadowViewProjection1 = csm.cascades[1].projection;
            params.shadowViewProjection2 = csm.cascades[2].projection;
            params.shadowViewProjection3 = csm.cascades[3].projection;
            params.shadowCascadeSplits   = csm.splits;
            params.shadowCameraForward   = {csm.cameraForward.x, csm.cameraForward.y, csm.cameraForward.z, csm.maxShadowDistance};
            params.shadowControl         = {clipYSign, static_cast<float>(csm.cascadeCount), csm.fadeFraction, 0.f};
        }
        params.cameraPosition = {cameraPosition.x, cameraPosition.y, cameraPosition.z, reverseZ ? 1.f : 0.f};
        params.viewport       = {static_cast<float>(halfExtent.width), static_cast<float>(halfExtent.height), static_cast<float>(extent.width),
                                 static_cast<float>(extent.height)};
        params.sunDirection   = {godRaysLighting.toSun.x, godRaysLighting.toSun.y, godRaysLighting.toSun.z, godRaysLighting.sunIntensity};
        params.sunColor     = {godRaysLighting.sunColor.x * gr.tint.x, godRaysLighting.sunColor.y * gr.tint.y, godRaysLighting.sunColor.z * gr.tint.z,
                               gr.anisotropy};
        params.volumeParams = {gr.density, gr.maxDistance, gr.heightFalloff, gr.baseHeight};
        params.tuning       = {gr.intensity, static_cast<float>(gr.steps), godRaysLighting.framePhase,
                         (godRaysLighting.hasShadow && godRaysLighting.shadowPlan) ? 1.f : 0.f};

        const RasterImageView shadowArrayView{
            .type = ImageViewType::VIEW_2D_ARRAY, .baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = ShadowCascadePlan::MAX_CASCADES};
        const SamplerPtr activeShadowSampler = godRaysLighting.shadowSampler ? godRaysLighting.shadowSampler : nearestClampSampler;
        {
            PassResourceBindings bindings(shared::GetGodRaysPassReflection());
            if (const auto r = bindings.UniformData(shared::GodRaysPassBindings::gGodRays, params); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GodRaysPassBindings::gGodRaysDepth, sceneDepth); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GodRaysPassBindings::gGodRaysShadow, godRaysLighting.shadowMap, shadowArrayView);
                std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Sampler(shared::GodRaysPassBindings::gGodRaysShadowSampler, activeShadowSampler);
                std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            FrameRasterPass pass;
            pass.color        = std::get<GraphImageHandle>(shaftsImg);
            pass.load         = LoadOp::CLEAR;
            pass.profileLabel = "scene.godrays";
            RasterDraw draw;
            draw.shader              = godRaysShader;
            draw.scissor             = {.offset = {0, 0}, .extent = halfExtent};
            draw.command.vertexCount = 3;
            const std::array<const PassResourceBindings *, 1> groups{&bindings};
            if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            pass.draws.push_back(std::move(draw));
            if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
        }
        {
            PassResourceBindings bindings(shared::GetGodRaysPassReflection());
            if (const auto r = bindings.UniformData(shared::GodRaysPassBindings::gGodRays, params); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GodRaysPassBindings::gGodRaysDepth, sceneDepth); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            if (const auto r = bindings.Image(shared::GodRaysPassBindings::gGodRaysShafts, std::get<GraphImageHandle>(shaftsImg));
                std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            FrameRasterPass pass;
            pass.color        = colorTarget;
            pass.load         = LoadOp::LOAD;
            pass.profileLabel = "scene.godrays.composite";
            RasterDraw draw;
            draw.shader              = godRaysCompositeShader;
            draw.scissor             = {.offset = {0, 0}, .extent = extent};
            draw.command.vertexCount = 3;
            // Additive in-place composite avoids allocating a redundant full-resolution HDR transient target.
            draw.blend = {
                .blendEn      = true,
                .writeMask    = 0x7,
                .srcColor     = BlendFactor::ONE,
                .dstColor     = BlendFactor::ONE,
                .srcAlpha     = BlendFactor::ZERO,
                .dstAlpha     = BlendFactor::ONE,
                .colorBlendOp = BlendOp::ADD,
                .alphaBlendOp = BlendOp::ADD,
            };
            const std::array<const PassResourceBindings *, 1> groups{&bindings};
            if (const auto r = PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
            pass.draws.push_back(std::move(draw));
            if (const auto r = context.Fullscreen(std::move(pass)); std::holds_alternative<FrameError>(r))
                return std::get<FrameError>(r);
        }
        return colorTarget;
    }

    std::variant<FrameError, GraphImageHandle> ScenePostProcessRenderer::Render(FrameGraphBuildContext         &context,
                                                                                GraphImageHandle                colorTarget,
                                                                                GraphImageHandle                sceneDepth,
                                                                                Extent2D                        extent,
                                                                                PixelFormat                     hdrFormat,
                                                                                const Matrix4                  &viewProjection,
                                                                                const Matrix4                  &projection,
                                                                                const Vector3                  &cameraPosition,
                                                                                RenderDepthMode                 depthMode,
                                                                                const ScenePostProcessSettings &settings,
                                                                                const GodRaysLightingInput     &godRaysLighting)
    {
        if (!settings.RequiresSceneDepth()) {
            return colorTarget;
        }
        GraphImageHandle current = colorTarget;
        if (settings.gtao.enabled) {
            const auto r = RenderGtao(context, current, sceneDepth, extent, projection, depthMode, settings.gtao, godRaysLighting.framePhase);
            if (const auto *err = std::get_if<FrameError>(&r))
                return *err;
            current = std::get<GraphImageHandle>(r);
        }
        if (settings.ssr.enabled) {
            const auto r = RenderSsr(context, current, sceneDepth, extent, hdrFormat, viewProjection, cameraPosition, depthMode, settings.ssr);
            if (const auto *err = std::get_if<FrameError>(&r))
                return *err;
            current = std::get<GraphImageHandle>(r);
        }
        if (settings.godRays.enabled) {
            const auto r =
                RenderGodRays(context, current, sceneDepth, extent, viewProjection, cameraPosition, depthMode, settings.godRays, godRaysLighting);
            if (const auto *err = std::get_if<FrameError>(&r))
                return *err;
            current = std::get<GraphImageHandle>(r);
        }
        return current;
    }

    void ScenePostProcessRenderer::Reset()
    {
        occlusionCuller.Reset();
        gtaoShader.Reset(nullptr);
        gtaoCompositeShader.Reset(nullptr);
        ssrShader.Reset(nullptr);
        godRaysShader.Reset(nullptr);
        godRaysCompositeShader.Reset(nullptr);
        nearestClampSampler.Reset(nullptr);
    }

} // namespace sky::aurora
