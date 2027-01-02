//
// Created on 2026/12/17.
//

#include <water/render/WaterRenderFeature.h>

#include "WaterRenderInternal.h"
#include <algorithm>
#include <array>
#include <aurora/rhi/Core.h>
#include <aurora/shader/ShaderTechnique.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace sky::water {
    namespace {
        constexpr uint64_t kMaxCustomMeshBytes = 64ull * 1024ull * 1024ull;

        bool FiniteVec4(const Vector4 &v) noexcept
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
        }

        bool IsIdentityMatrix(const Matrix4 &m) noexcept
        {
            const Matrix4 id = aurora::RenderIdentityMatrix();
            for (uint32_t i = 0u; i < 16u; ++i) {
                if (m.v[i] != id.v[i])
                    return false;
            }
            return true;
        }

        std::optional<aurora::RendererError> ValidateCustomMeshPatch(const WaterMeshPatch &mesh, aurora::RendererErrorCode errorCode)
        {
            if (mesh.vertices.empty() != mesh.indices.empty()) {
                return aurora::RendererError{errorCode, "Water custom mesh vertices and indices must both be empty or non-empty"};
            }
            if (mesh.vertices.empty())
                return {};
            if ((mesh.indices.size() % 3u) != 0u || mesh.vertices.size() > std::numeric_limits<uint32_t>::max() ||
                mesh.indices.size() > std::numeric_limits<uint32_t>::max()) {
                return aurora::RendererError{errorCode, "Water custom mesh topology or size is invalid"};
            }
            const uint64_t vertBytes = static_cast<uint64_t>(mesh.vertices.size()) * sizeof(WaterMeshVertex);
            const uint64_t idxBytes  = static_cast<uint64_t>(mesh.indices.size()) * sizeof(uint32_t);
            if (vertBytes > kMaxCustomMeshBytes || idxBytes > kMaxCustomMeshBytes) {
                return aurora::RendererError{errorCode, "Water custom mesh exceeds maximum size"};
            }
            for (const auto &v : mesh.vertices) {
                if (!FiniteVec4(v.positionAndU) || !FiniteVec4(v.normalAndV)) {
                    return aurora::RendererError{errorCode, "Water custom mesh vertex contains non-finite values"};
                }
            }
            const uint32_t vCount = static_cast<uint32_t>(mesh.vertices.size());
            for (const uint32_t idx : mesh.indices) {
                if (idx >= vCount) {
                    return aurora::RendererError{errorCode, "Water custom mesh index out of range"};
                }
            }
            return {};
        }

        std::variant<aurora::RendererError, const WaterFrameSnapshot *>
        DecodeWaterSnapshot(const aurora::FrameExtensionPayload &payload)
        {
            if (payload.feature != Name("water.surface") || payload.outputs.empty() ||
                std::any_of(payload.outputs.begin(), payload.outputs.end(), [](const aurora::ViewportId &id) { return !id.IsValid(); })) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water payload envelope"};
            }
            if (!payload.bytes.empty()) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Water payload must not contain wire bytes"};
            }
            const auto *snapshot = aurora::CastExtensionSnapshot<WaterFrameSnapshot>(payload.snapshot);
            if (!snapshot) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET,
                                             "Water payload snapshot is missing or has wrong type"};
            }
            if (snapshot->frame.drawCount == 0u || snapshot->frame.drawCount > WaterStateLimits::MAX_RENDER_WATER_BODIES) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water snapshot drawCount"};
            }
            if (snapshot->drawExtras.size() != snapshot->frame.drawCount) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Water snapshot drawExtras count mismatch"};
            }
            if (const auto error = ValidateWaterRenderFrame(snapshot->frame)) {
                return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, error->message};
            }
            for (uint32_t i = 0u; i < snapshot->frame.drawCount; ++i) {
                const auto &extra = snapshot->drawExtras[i];
                if (extra.flowResourceIndex != std::numeric_limits<uint32_t>::max() &&
                    extra.flowResourceIndex >= payload.resources.size()) {
                    return aurora::RendererError{aurora::RendererErrorCode::INVALID_PACKET, "Invalid water flow resource index"};
                }
                if (extra.customMesh) {
                    if (const auto meshErr = ValidateCustomMeshPatch(*extra.customMesh, aurora::RendererErrorCode::INVALID_PACKET)) {
                        return *meshErr;
                    }
                }
            }
            return snapshot;
        }
    } // namespace

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &frame, aurora::ViewportId output)
    {
        return EncodeWaterFrame(frame, output, {});
    }

    std::variant<aurora::RendererError, aurora::FrameExtensionPayload>
    EncodeWaterFrame(const WaterRenderFrame &frame, aurora::ViewportId output, std::span<const WaterEncodedDrawExtras> extras)
    {
        if (const auto error = ValidateWaterRenderFrame(frame))
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, error->message};
        if (!frame.enabled || !output.IsValid() || frame.drawCount == 0u)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water output, enabled state, or draws are invalid"};
        if (!extras.empty() && extras.size() != frame.drawCount)
            return aurora::RendererError{aurora::RendererErrorCode::INVALID_ARGUMENT, "Water draw extras count mismatch"};

        auto snapshot        = std::make_shared<WaterFrameSnapshot>();
        snapshot->frame      = frame;
        snapshot->drawExtras.resize(frame.drawCount);

        for (uint32_t i = 0u; i < frame.drawCount; ++i) {
            auto &draw = snapshot->frame.draws[i];
            for (uint32_t wi = draw.whirlpoolCount; wi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++wi)
                draw.whirlpools[wi] = {};
            for (uint32_t bi = draw.breakingWaveCount; bi < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bi)
                draw.breakingWaves[bi] = {};

            if (!extras.empty()) {
                if (extras[i].customMesh) {
                    if (const auto meshErr = ValidateCustomMeshPatch(*extras[i].customMesh, aurora::RendererErrorCode::INVALID_ARGUMENT)) {
                        return *meshErr;
                    }
                }
                snapshot->drawExtras[i] = extras[i];
            }
        }
        for (uint32_t i = frame.drawCount; i < WaterStateLimits::MAX_RENDER_WATER_BODIES; ++i) {
            snapshot->frame.draws[i] = {};
        }

        aurora::FrameExtensionPayload payload;
        payload.feature  = Name("water.surface");
        payload.outputs  = {output};
        payload.snapshot = std::move(snapshot);
        return payload;
    }

    std::variant<aurora::RendererError, WaterRenderFrame> DecodeWaterRenderFrame(const aurora::FrameExtensionPayload &payload)
    {
        const auto decoded = DecodeWaterSnapshot(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return *error;
        return std::get<const WaterFrameSnapshot *>(decoded)->frame;
    }

    std::optional<aurora::RendererError> WaterRenderFeature::Validate(const aurora::FrameExtensionPayload &payload) const
    {
        const auto decoded = DecodeWaterSnapshot(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return *error;
        return {};
    }

    aurora::FrameOperationResult WaterRenderFeature::OnPrepare(aurora::FrameFeaturePrepareContext &context)
    {
        const auto info       = context.GetRendererInfo();
        const bool sameDevice = preparedBackend && backend == info.backend;
        if (!sameDevice) {
            shaders                    = {};
            depthShaders               = {};
            depthAttributesByVariant   = {};
            surfaceShaders             = {};
            reactiveShaders            = {};
            flowSampler                = {};
            sceneColorSampler          = {};
            depthSampler               = {};
            detailImage                = {};
            detailImageSupported       = true;
            detailImageUploadedGraph   = 0u;
            fftH0Image                 = {};
            fftH0Supported             = true;
            fftH0Key                   = {};
            pendingFftH0Key.reset();
            pendingFftH0Seq.reset();
            pendingFftH0GraphId = 0u;
            flowFallback.Reset();
            fftFallback.Reset();
            sceneFallback.Reset();
            identityInstanceGpu.Reset();
            oceanSeedGpuCache.clear();
            staticInstanceCache.clear();
            oceanOctreeCache.clear();
            unitGridCache.clear();
            customMeshGpuCache.clear();
            for (auto &m : polarFunnelGpu)
                m.Reset();
            for (auto &m : plungingRibbonGpu)
                m.Reset();
            persistentBuffersSupported = true;
            preparedBackend            = false;
        }

        const bool hadDepth0 = sameDevice && depthShaders[0].IsValid();

        aurora::ShaderTechnique depthTech;
        depthTech.vertex   = {.relativePath = "water/WaterDepth.slang", .entry = "VSMain"};
        depthTech.fragment = {.relativePath = "water/WaterDepth.slang", .entry = "FSMain"};
        depthTech.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), 0u, aurora::ShaderVariantType::BOOL});

        const auto makeCompute = [](const char *path, const char *entry) {
            aurora::ShaderTechnique t;
            t.compute = {.relativePath = path, .entry = entry};
            return t;
        };
        const auto makeRaster = [](const char *path, const char *vert, const char *frag) {
            aurora::ShaderTechnique t;
            t.vertex   = {.relativePath = path, .entry = vert};
            t.fragment = {.relativePath = path, .entry = frag};
            return t;
        };

        const std::array<aurora::ShaderBatchEntry, 10> batch = {{
            {makeCompute("water/WaterFftHorizontal.slang", "CSInitSpectrum"), &shaders[static_cast<size_t>(Program::FFT_INIT)], true},
            {makeCompute("water/WaterFftHorizontal.slang", "CSMain"), &shaders[static_cast<size_t>(Program::FFT_HORIZ)], true},
            {makeCompute("water/WaterFftVertical.slang", "CSMain"), &shaders[static_cast<size_t>(Program::FFT_VERT)], true},
            {makeCompute("water/WaterFftMip.slang", "CSMain"), &shaders[static_cast<size_t>(Program::FFT_MIP)], true},
            {makeCompute("water/WaterHiZ.slang", "CSBuildBase"), &shaders[static_cast<size_t>(Program::HIZ_BASE)], true},
            {makeCompute("water/WaterHiZ.slang", "CSMipChain"), &shaders[static_cast<size_t>(Program::HIZ_MIP)], true},
            {makeCompute("water/WaterMeshletCull.slang", "CSInit"), &shaders[static_cast<size_t>(Program::MESHLET_INIT)], true},
            {makeCompute("water/WaterMeshletCull.slang", "CSMain"), &shaders[static_cast<size_t>(Program::MESHLET_CULL)], true},
            {makeRaster("water/WaterSceneCopy.slang", "VSMain", "FSMain"), &shaders[static_cast<size_t>(Program::SCENE_COPY)], true},
            {std::move(depthTech), &depthShaders[0], true},
        }};

        if (auto res = aurora::PrepareShaderBatch(context, files, batch); std::holds_alternative<aurora::FrameError>(res)) {
            return res;
        }

        backend         = info.backend;
        preparedBackend = true;

        if (!hadDepth0) {
            const auto refl = context.GetShaderReflection(depthShaders[0]);
            if (!refl) {
                (void)context.DestroyShader(depthShaders[0]);
                depthShaders[0] = {};
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterDepth shader reflection is unavailable"};
            }
            std::array<aurora::RasterVertexAttribute, 4> attrs;
            if (const auto attrErr = detail::BuildDepthAttributes(*refl, attrs)) {
                (void)context.DestroyShader(depthShaders[0]);
                depthShaders[0] = {};
                return *attrErr;
            }
            depthAttributesByVariant[0] = std::move(attrs);
        }

        return aurora::FrameOperationComplete{};
    }

    aurora::FrameOperationResult WaterRenderFeature::OnBuildStage(aurora::RenderStage                  stage,
                                                                  aurora::FrameGraphBuildContext      &context,
                                                                  const aurora::SceneStageViewContext &viewContext,
                                                                  const aurora::FrameExtensionPayload &payload)
    {
        if (stage != aurora::RenderStage::SKY_AND_MEDIUM) {
            return aurora::FrameOperationComplete{};
        }

        const auto decoded = DecodeWaterSnapshot(payload);
        if (const auto *error = std::get_if<aurora::RendererError>(&decoded))
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, error->message};

        if (!shaders[static_cast<size_t>(Program::FFT_INIT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_HORIZ)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_VERT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::FFT_MIP)].IsValid() ||
            !shaders[static_cast<size_t>(Program::HIZ_BASE)].IsValid() ||
            !shaders[static_cast<size_t>(Program::HIZ_MIP)].IsValid() ||
            !shaders[static_cast<size_t>(Program::MESHLET_INIT)].IsValid() ||
            !shaders[static_cast<size_t>(Program::MESHLET_CULL)].IsValid() ||
            !shaders[static_cast<size_t>(Program::SCENE_COPY)].IsValid() || !depthShaders[0].IsValid() ||
            !viewContext.color.graph || !viewContext.depth.graph || !viewContext.extent.width || !viewContext.extent.height) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Water shader or scene attachments are unavailable"};
        }

        const auto &snapshot = *std::get<const WaterFrameSnapshot *>(decoded);
        const auto &frame    = snapshot.frame;
        if (!frame.enabled || frame.drawCount == 0u)
            return aurora::FrameOperationComplete{};

        ++buildTick;
        if (buildTick == 0u)
            buildTick = 1u;

        const auto caps      = context.GetBackendCapabilities();
        const auto colorDesc = context.GetImageDescriptor(viewContext.color);

        const aurora::PixelFormat stageColorFormat   = colorDesc ? colorDesc->format : aurora::PixelFormat::UNDEFINED;
        const uint32_t            blockBytes         = aurora::GetImageFormatInfo(stageColorFormat).blockSize;
        const uint32_t            stageColorBytes    = blockBytes > 0u ? blockBytes : 16u;
        const uint32_t            compositeDebugMode = static_cast<uint32_t>(frame.compositeShading.debugView);
        const bool                wantDebug          = compositeDebugMode != 0u;
        const uint32_t            totalTileBytes     = 8u + 4u + 4u + stageColorBytes + (viewContext.temporalResponse.graph ? 4u : 0u);
        const bool                useTileLocalRead =
            caps.supportsTileLocalRead && (caps.maxTileColorBytesPerPixel == 0u || totalTileBytes <= caps.maxTileColorBytesPerPixel);

        const auto compileSpecializedShader = [&](const char *path,
                                                  const char *vertEntry,
                                                  const char *fragEntry,
                                                  bool tileLocalRead,
                                                  bool includeTileKey,
                                                  bool debugVariant,
                                                  aurora::ShaderHandle &outShader) -> aurora::FrameOperationResult {
            aurora::ShaderTechnique technique;
            technique.vertex   = {.relativePath = path, .entry = vertEntry};
            technique.fragment = {.relativePath = path, .entry = fragEntry};
            if (includeTileKey) {
                technique.variant.entries.push_back(
                    {Name("AURORA_TILE_LOCAL_READ"), tileLocalRead ? 1u : 0u, aurora::ShaderVariantType::BOOL});
            }
            technique.variant.entries.push_back({Name("WATER_DEBUG_VIEW"), debugVariant ? 1u : 0u, aurora::ShaderVariantType::BOOL});
            auto compiled = aurora::CompileShaderTechnique(files, backend, technique);
            if (const auto *error = std::get_if<aurora::RendererError>(&compiled))
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, error->message};
            auto created = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<aurora::FrameError>(&created))
                return *error;
            outShader = std::get<aurora::ShaderHandle>(created);
            return aurora::FrameOperationComplete{};
        };

        const uint32_t depthVarIdx    = wantDebug ? 1u : 0u;
        const uint32_t surfaceVarIdx  = (useTileLocalRead ? 1u : 0u) | (wantDebug ? 2u : 0u);
        const uint32_t reactiveVarIdx = useTileLocalRead ? 1u : 0u;

        if (!depthShaders[depthVarIdx].IsValid()) {
            aurora::ShaderHandle compiledDepth;
            if (auto res = compileSpecializedShader("water/WaterDepth.slang", "VSMain", "FSMain", false, false, wantDebug,
                                                    compiledDepth);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
            const auto refl = context.GetShaderReflection(compiledDepth);
            if (!refl) {
                (void)context.DestroyShader(compiledDepth);
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "WaterDepth shader reflection is unavailable"};
            }
            std::array<aurora::RasterVertexAttribute, 4> attrs;
            if (const auto attrErr = detail::BuildDepthAttributes(*refl, attrs)) {
                (void)context.DestroyShader(compiledDepth);
                return *attrErr;
            }
            depthShaders[depthVarIdx]             = compiledDepth;
            depthAttributesByVariant[depthVarIdx] = std::move(attrs);
        }
        if (!surfaceShaders[surfaceVarIdx].IsValid()) {
            if (auto res = compileSpecializedShader("water/WaterSurface.slang", "VSMain", "FSMain", useTileLocalRead, true, wantDebug,
                                                    surfaceShaders[surfaceVarIdx]);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }
        if (viewContext.temporalResponse.graph && !reactiveShaders[reactiveVarIdx].IsValid()) {
            if (auto res = compileSpecializedShader("water/WaterSurface.slang", "VSReactive", "FSReactive", useTileLocalRead, true, false,
                                                    reactiveShaders[reactiveVarIdx]);
                std::holds_alternative<aurora::FrameError>(res))
                return res;
        }
        const auto &activeDepthShader = depthShaders[depthVarIdx];
        const auto &activeDepthAttrs  = depthAttributesByVariant[depthVarIdx];

        const bool hasExplicitClip = !IsIdentityMatrix(viewContext.sceneToLogical) || !IsIdentityMatrix(viewContext.logicalToClip);
        Matrix4    projClip{};
        if (hasExplicitClip) {
            projClip = viewContext.logicalToClip * viewContext.sceneToLogical * viewContext.view.view.projection;
        } else {
            const auto target         = context.GetOutput(viewContext.view.view.output);
            Matrix4    sceneToLogical = aurora::RenderIdentityMatrix();
            sceneToLogical.v[5]       = -1.f;
            const Matrix4 logicalClip = target ? target->logicalToClip : viewContext.logicalToClip;
            projClip                  = logicalClip * sceneToLogical * viewContext.view.view.projection;
        }
        const Matrix4 viewProj = !IsIdentityMatrix(viewContext.jitteredViewProjection)
                                     ? viewContext.jitteredViewProjection
                                     : (projClip * viewContext.view.view.view);

        const auto invViewProj = viewProj.Inverse();
        const auto camera      = viewContext.view.view.view.Inverse();
        for (uint32_t i = 0u; i < 16u; ++i) {
            if (!std::isfinite(invViewProj.v[i]) || !std::isfinite(camera.v[i]))
                return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Water requires invertible camera matrices"};
        }

        const bool  isPerspLayout = std::abs(projClip.v[2]) < 1e-5f && std::abs(projClip.v[3]) < 1e-5f &&
                                    std::abs(projClip.v[6]) < 1e-5f && std::abs(projClip.v[7]) < 1e-5f &&
                                    std::abs(projClip.v[15]) < 1e-5f && std::abs(projClip.v[11]) > 1e-5f;
        const float projA         = isPerspLayout ? (projClip.v[10] / projClip.v[11]) : 0.f;
        const float projB         = isPerspLayout ? (projClip.v[14] / projClip.v[11]) : 1.f;
        const bool  isFastPersp   = isPerspLayout && std::isfinite(projA) && std::isfinite(projB) && std::abs(projB) > 1e-5f &&
                                    std::abs(0.5f - projA) > 1e-3f;

        if (!flowSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter     = aurora::Filter::LINEAR;
            samplerDesc.magFilter     = aurora::Filter::LINEAR;
            samplerDesc.mipmapMode    = aurora::MipFilter::LINEAR;
            samplerDesc.addressModeU  = aurora::WrapMode::REPEAT;
            samplerDesc.addressModeV  = aurora::WrapMode::REPEAT;
            samplerDesc.addressModeW  = aurora::WrapMode::REPEAT;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            flowSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        if (!sceneColorSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter     = aurora::Filter::LINEAR;
            samplerDesc.magFilter     = aurora::Filter::LINEAR;
            samplerDesc.mipmapMode    = aurora::MipFilter::LINEAR;
            samplerDesc.addressModeU  = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeV  = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeW  = aurora::WrapMode::CLAMP_TO_EDGE;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            sceneColorSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        if (!depthSampler.IsValid()) {
            aurora::Sampler::Descriptor samplerDesc;
            samplerDesc.minFilter     = aurora::Filter::NEAREST;
            samplerDesc.magFilter     = aurora::Filter::NEAREST;
            samplerDesc.mipmapMode    = aurora::MipFilter::NEAREST;
            samplerDesc.addressModeU  = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeV  = aurora::WrapMode::CLAMP_TO_EDGE;
            samplerDesc.addressModeW  = aurora::WrapMode::CLAMP_TO_EDGE;
            const auto createdSampler = context.CreateSampler(samplerDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&createdSampler))
                return *error;
            depthSampler = std::get<aurora::SamplerHandle>(createdSampler);
        }

        const bool    reverseDepth = viewContext.reverseDepth || (viewContext.view.view.depthMode == aurora::RenderDepthMode::REVERSE);
        const Vector3 cameraPos{camera.v[12], camera.v[13], camera.v[14]};
        const Vector4 cameraVec{cameraPos.x, cameraPos.y, cameraPos.z, viewContext.view.view.projection.v[15] != 0.f ? 1.f : 0.f};
        const Vector4 displayVec{1.f / static_cast<float>(viewContext.extent.width), 1.f / static_cast<float>(viewContext.extent.height),
                                 -1.f, static_cast<float>(frame.drawCount)};
        const Vector4 depthPolicy{reverseDepth ? 1.f : 0.f, projA, isFastPersp ? 1.f : 0.f, projB};
        const bool    hasSceneColor = colorDesc && colorDesc->usage.TestBit(aurora::ImageUsageFlagBit::SAMPLED);

        auto detailRes = WaterRenderAccess::EnsureDetailTexture(*this, context);
        if (const auto *error = std::get_if<aurora::FrameError>(&detailRes))
            return *error;
        const auto detailTexHandle = std::get<aurora::GraphImageHandle>(detailRes);

        auto fftRes = WaterRenderAccess::BuildFftPasses(*this, context, frame);
        if (const auto *error = std::get_if<aurora::FrameError>(&fftRes))
            return *error;
        const auto &fftResult = std::get<detail::WaterFftPassResult>(fftRes);

        const bool  isPerspective = viewContext.view.view.projection.v[15] == 0.f && std::abs(viewContext.view.view.projection.v[5]) > 1e-4f;
        const float refHeight     = std::min(static_cast<float>(viewContext.extent.height), 1080.f);
        const float projScaleY    = isPerspective ? (std::abs(viewContext.view.view.projection.v[5]) * refHeight * 0.5f) : 0.f;

        std::array<Vector4, 6> frustumPlanes{};
        {
            const Vector4 r0{viewProj[0][0], viewProj[1][0], viewProj[2][0], viewProj[3][0]};
            const Vector4 r1{viewProj[0][1], viewProj[1][1], viewProj[2][1], viewProj[3][1]};
            const Vector4 r2{viewProj[0][2], viewProj[1][2], viewProj[2][2], viewProj[3][2]};
            const Vector4 r3{viewProj[0][3], viewProj[1][3], viewProj[2][3], viewProj[3][3]};
            frustumPlanes[0] = r3 + r0;
            frustumPlanes[1] = r3 - r0;
            frustumPlanes[2] = r3 + r1;
            frustumPlanes[3] = r3 - r1;
            frustumPlanes[4] = r2;
            frustumPlanes[5] = r3 - r2;
        }

        detail::BuildBufferDedupMap           dedup;
        detail::WaterHiZState                 hizState{};
        std::optional<aurora::GraphImageHandle> flowFallbackHandle;
        std::vector<detail::PendingDepthDraw> pendingDepthDraws;
        std::vector<detail::WaterTierBucket>  buckets;
        const uint64_t                        viewKey     = detail::MakeViewKey(viewContext.view.id, viewContext.view.view.output);
        const uint32_t                        activeDraws = frame.drawCount;

        for (uint32_t bodyIdx = 0u; bodyIdx < activeDraws; ++bodyIdx) {
            const auto &bodyDraw = frame.draws[bodyIdx];
            const auto &extra    = snapshot.drawExtras[bodyIdx];

            const bool hasCustomMesh = extra.customMesh && !extra.customMesh->vertices.empty() && !extra.customMesh->indices.empty();

            bool                     hasFlowMap = false;
            aurora::GraphImageHandle flowMapHandle;
            if (extra.flowResourceIndex != std::numeric_limits<uint32_t>::max() && extra.flowResourceIndex < payload.resources.size()) {
                if (const auto resolved = context.ResolveImage(payload.resources[extra.flowResourceIndex])) {
                    flowMapHandle = *resolved;
                    hasFlowMap    = true;
                }
            }
            if (!hasFlowMap) {
                if (!flowFallbackHandle) {
                    auto fb = WaterRenderAccess::EnsurePersistentColor1x1(context, flowFallback, "water.flow.fallback",
                                                                          {128u, 128u, 0u, 255u},
                                                                          aurora::ClearValue{0.5f, 0.5f, 0.0f, 1.0f});
                    if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                        return *error;
                    flowFallbackHandle = std::get<aurora::GraphImageHandle>(fb);
                }
                flowMapHandle = *flowFallbackHandle;
            }

            const detail::WaterDepthPassResources depthResources{
                .sceneDepth   = viewContext.depth,
                .flowMap      = flowMapHandle,
                .flowSampler  = flowSampler,
                .depthSampler = depthSampler,
                .detailTex    = detailTexHandle,
                .fftDisp      = fftResult.disp,
                .fftDeriv     = fftResult.deriv,
            };

            const float              packedDebugAndFlow = static_cast<float>((compositeDebugMode << 1u) | (hasFlowMap ? 1u : 0u));
            const uint32_t           waveCount          = std::min(bodyDraw.gerstner.waveCount, WaterStateLimits::MAX_GERSTNER_WAVES);
            const float              waveCountNorm      = std::max(1.f, static_cast<float>(waveCount));
            const float              phaseSec           = static_cast<float>(frame.wavePhaseSeconds);
            shared::WaterDepthParams depthParams{};
            depthParams.viewProjection             = viewProj;
            depthParams.inverseViewProjection      = invViewProj;
            depthParams.modelMatrix                = bodyDraw.modelMatrix;
            depthParams.normalMatrix               = detail::ComputeNormalMatrix(bodyDraw.modelMatrix);
            depthParams.camera                     = cameraVec;
            depthParams.display                    = displayVec;
            depthParams.depthPolicy                = depthPolicy;
            depthParams.surfaceLevel               = {bodyDraw.baseElevation, bodyDraw.bedElevation,
                                                      static_cast<float>(bodyDraw.gerstner.waveCount),
                                                      static_cast<float>(bodyDraw.bodyType)};
            depthParams.windAndTime                = {frame.wind.x, frame.wind.y, frame.wind.z, phaseSec};
            depthParams.bodyParams                 = {bodyDraw.shading.foam.enabled ? bodyDraw.shading.foam.crestFoamScale : 0.f,
                                                      bodyDraw.shading.foam.shorelineFoamWidth,
                                                      bodyDraw.shading.foam.enabled ? bodyDraw.shorelineFoamIntensity : 0.f,
                                                      static_cast<float>(bodyDraw.gpuImpulseCount)};
            depthParams.flowParams                 = {bodyDraw.flowVelocity.x, bodyDraw.flowVelocity.y, bodyDraw.flowMapStrength,
                                                      bodyDraw.flowUvScale};
            depthParams.cascadeParams              = {static_cast<float>(bodyDraw.bodyType), bodyDraw.waterfallDropAndSpeed.x,
                                                      bodyDraw.waterfallDropAndSpeed.y, packedDebugAndFlow};
            depthParams.waveletParams              = bodyDraw.waveletParams;
            depthParams.whirlpoolParams            = bodyDraw.whirlpoolParams;
            depthParams.whirlpoolMotionAndBreaking = bodyDraw.whirlpoolMotionAndBreaking;
            depthParams.proceduralMisc             = bodyDraw.proceduralMisc;
            depthParams.lakeRippleOrWaterfall      = bodyDraw.lakeRippleOrWaterfall;
            depthParams.bodyMeta                   = {static_cast<float>(bodyIdx), hasCustomMesh ? 1.f : 0.f, 0.f, 0.f};
            const bool bodyUsesFft                 = fftResult.active && (bodyDraw.bodyType == WaterBodyType::OCEAN);
            depthParams.fftCascadeInvLengths       = bodyUsesFft
                                                         ? Vector4{1.f / fftResult.params.cascadeLengths[0],
                                                                   1.f / fftResult.params.cascadeLengths[1],
                                                                   1.f / fftResult.params.cascadeLengths[2], 1.f}
                                                         : Vector4{0.f, 0.f, 0.f, 0.f};
            detail::FillDepthAnomalyParams(depthParams, bodyDraw, frame.wavePhaseSeconds);

            if (hasCustomMesh || bodyDraw.geometry.type != WaterGeometryType::INFINITE_OCEAN_MESH ||
                bodyDraw.bodyType != WaterBodyType::OCEAN) {
                const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
                for (uint32_t wi = 0u; wi < wpCount; ++wi) {
                    const uint32_t wpFlags                 = static_cast<uint32_t>(depthParams.whirlpoolFoamAndSeed[wi].w + 0.5f);
                    depthParams.whirlpoolFoamAndSeed[wi].w = static_cast<float>(wpFlags & ~2u);
                }
                const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
                for (uint32_t bi = 0u; bi < bwCount; ++bi) {
                    const uint32_t bwFlags           = static_cast<uint32_t>(depthParams.breakingTiming[bi].w + 0.5f);
                    depthParams.breakingTiming[bi].w = static_cast<float>(bwFlags & ~4u);
                }
            }

            const auto setWaveSteepness = [&](uint32_t idx, float val) noexcept {
                switch (idx) {
                case 0u:
                    depthParams.waveSteepness.x = val;
                    break;
                case 1u:
                    depthParams.waveSteepness.y = val;
                    break;
                case 2u:
                    depthParams.waveSteepness.z = val;
                    break;
                case 3u:
                    depthParams.waveSteepness.w = val;
                    break;
                default:
                    break;
                }
            };
            for (uint32_t i = 0u; i < WaterStateLimits::MAX_GERSTNER_WAVES; ++i) {
                const auto  &w         = bodyDraw.gerstner.waves[i];
                const float  dirX      = std::cos(w.directionRadians);
                const float  dirZ      = std::sin(w.directionRadians);
                const float  wl        = std::max(w.wavelength, 0.08f);
                const float  k         = (2.f * detail::kPi) / wl;
                const float  omega     = std::sqrt(detail::kGravity * k) * w.speedScale;
                const float  wa        = k * w.amplitude;
                const float  q         = (w.amplitude > 1e-5f) ? (w.steepness / std::max(wa * waveCountNorm, 1e-4f)) : 0.f;
                const double timePhase = std::fmod(static_cast<double>(omega) * frame.wavePhaseSeconds, 2.0 * static_cast<double>(detail::kPi));
                depthParams.waveDirections[i] = {dirX, dirZ, k, w.phaseOffset - static_cast<float>(timePhase)};
                depthParams.waveParams[i]     = {q * w.amplitude, w.amplitude, q * wa, wa};
                setWaveSteepness(i, w.steepness);
            }
            for (uint32_t i = 0u; i < WaterStateLimits::MAX_GPU_WAVE_IMPULSES; ++i) {
                depthParams.impulseOrigins[i] = bodyDraw.impulseOriginsRadii[i];
                depthParams.impulseParams[i]  = bodyDraw.impulseAmpsDirs[i];
            }

            const auto makeDepthDraw = [&](const detail::ResolvedMeshBinding &mesh,
                                           const aurora::RasterBufferRange   &instanceRange,
                                           uint32_t                           instanceCount) {
                aurora::RasterDraw draw;
                draw.shader        = activeDepthShader;
                draw.scissor       = {{0, 0}, viewContext.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({mesh.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back({instanceRange, sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                draw.indexed = aurora::RasterIndexedDraw{
                    mesh.ibRange,
                    mesh.indexType,
                    aurora::CmdDrawIndexed{mesh.indexCount, instanceCount, 0u, 0, 0u},
                };
                return draw;
            };

            if (hasCustomMesh) {
                auto meshRes = WaterRenderAccess::ResolveCustomMeshGpu(*this, context, dedup, extra.customMeshKey, *extra.customMesh);
                if (const auto *error = std::get_if<aurora::FrameError>(&meshRes))
                    return *error;
                const auto &meshBinding = std::get<detail::ResolvedMeshBinding>(meshRes);
                if (meshBinding.indexCount == 0u)
                    continue;

                // CustomMesh leaves VS morph off (patchMeta.w == 0), so bodyMeta.zw carry debug metadata.
                depthParams.bodyMeta.z =
                    static_cast<float>(std::clamp<long>(std::lround(std::sqrt(static_cast<double>(meshBinding.indexCount) / 6.0)), 4l, 64l));
                depthParams.bodyMeta.w =
                    std::max({bodyDraw.geometry.extentX, bodyDraw.geometry.extentZ, bodyDraw.waterfallDropAndSpeed.x, 1.f});

                auto instRes = WaterRenderAccess::ResolveIdentityInstanceBuffer(*this, context, dedup);
                if (const auto *error = std::get_if<aurora::FrameError>(&instRes))
                    return *error;

                aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                if (const auto err = detail::BindWaterDepthPass(depthParams, depthResources, depthBindings))
                    return *err;
                pendingDepthDraws.push_back(
                    {makeDepthDraw(meshBinding, std::get<aurora::RasterBufferRange>(instRes), 1u), std::move(depthBindings)});
                continue;
            }

            detail::WaterAnomalyHoles anomalyHoles{};
            struct DrawnAnomalyInstance {
                uint32_t index = 0u;
                uint32_t tier  = 0u;
            };
            std::vector<DrawnAnomalyInstance> drawnFunnels;
            std::vector<DrawnAnomalyInstance> drawnRibbons;

            const auto prepareOceanAnomalies = [&](float cullVertPad) {
                anomalyHoles = {};
                drawnFunnels.clear();
                drawnRibbons.clear();
                if (bodyDraw.bodyType != WaterBodyType::OCEAN)
                    return;

                const uint32_t wpCount = std::min(bodyDraw.whirlpoolCount, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS);
                for (uint32_t wi = 0u; wi < wpCount; ++wi) {
                    const auto &wp                         = bodyDraw.whirlpools[wi];
                    depthParams.whirlpoolFoamAndSeed[wi].w = wp.enabled ? 1.f : 0.f;
                    if (!wp.enabled || wp.mode != WhirlpoolMode::POLAR_FUNNEL)
                        continue;
                    const float   seamR  = wp.seamRadiusRatio * wp.outerRadius;
                    const float   rBound = seamR + std::max(0.35f, seamR * 0.025f);
                    const Vector3 bMin{wp.centerXZ.x - rBound, bodyDraw.baseElevation - wp.drawdownDepth - cullVertPad,
                                       wp.centerXZ.y - rBound};
                    const Vector3 bMax{wp.centerXZ.x + rBound, bodyDraw.baseElevation + wp.spiralWaveAmp + cullVertPad,
                                       wp.centerXZ.y + rBound};
                    if (!detail::IsAabbVisibleInFrustum(bMin, bMax, frustumPlanes))
                        continue;

                    const float    dist  = std::hypot(cameraPos.x - wp.centerXZ.x, cameraPos.z - wp.centerXZ.y);
                    const float    ratio = dist / std::max(wp.outerRadius, 0.1f);
                    const uint32_t tier  = (ratio < 2.2f) ? 0u : ((ratio < 5.0f) ? 1u : ((ratio < 10.f) ? 2u : 3u));

                    depthParams.whirlpoolFoamAndSeed[wi].w                                 = 3.f;
                    anomalyHoles.whirlpoolHoles[anomalyHoles.whirlpoolHoleCount++]         = {wp.centerXZ.x, wp.centerXZ.y, seamR, 1.f};
                    drawnFunnels.push_back({wi, tier});
                }

                const auto breakingAmpPhase = [](float phase) noexcept -> float {
                    const auto sstep = [](float e0, float e1, float x) noexcept -> float {
                        const float u = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
                        return u * u * (3.f - 2.f * u);
                    };
                    return sstep(0.f, 0.30f, phase) * (1.f - sstep(0.70f, 1.f, phase));
                };

                const uint32_t bwCount = std::min(bodyDraw.breakingWaveCount, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES);
                for (uint32_t bi = 0u; bi < bwCount; ++bi) {
                    const auto &bw                   = bodyDraw.breakingWaves[bi];
                    const float base                 = bw.enabled ? (bw.mode == BreakingWaveMode::PLUNGING_RIBBON ? 3.f : 1.f) : 0.f;
                    depthParams.breakingTiming[bi].w = base;
                    if (!bw.enabled || bw.mode != BreakingWaveMode::PLUNGING_RIBBON)
                        continue;
                    const float pWave   = ResolveBreakingWavePhase(bw, frame.wavePhaseSeconds);
                    float       peakAmp = 0.f;
                    for (int sIdx = 0; sIdx < 5; ++sIdx) {
                        const float offset = -0.12f + 0.06f * static_cast<float>(sIdx);
                        peakAmp            = std::max(peakAmp, breakingAmpPhase(std::clamp(pWave + offset, 0.f, 1.f)));
                    }
                    peakAmp *= bw.waveHeight;
                    if (peakAmp < 0.03f)
                        continue;
                    const float   dLenSq = bw.directionXZ.x * bw.directionXZ.x + bw.directionXZ.y * bw.directionXZ.y;
                    const float   invLen = dLenSq > 1e-8f ? (1.f / std::sqrt(dLenSq)) : 0.f;
                    const float   dirX   = dLenSq > 1e-8f ? bw.directionXZ.x * invLen : 1.f;
                    const float   dirZ   = dLenSq > 1e-8f ? bw.directionXZ.y * invLen : 0.f;
                    const float   halfL  = std::max(bw.crestLength * 0.5f, 0.1f);
                    const float   halfW  = std::max(bw.wavelength * 0.5f, 0.5f);
                    const float   bHalfW = halfW + bw.waveHeight * bw.curlStrength;
                    const float   extX   = std::abs(-dirZ) * halfL + std::abs(dirX) * bHalfW;
                    const float   extZ   = std::abs(dirX) * halfL + std::abs(dirZ) * bHalfW;
                    const Vector3 bMin{bw.centerXZ.x - extX, bodyDraw.baseElevation - bw.waveHeight * 0.6f - cullVertPad,
                                       bw.centerXZ.y - extZ};
                    const Vector3 bMax{bw.centerXZ.x + extX, bodyDraw.baseElevation + bw.waveHeight * 1.4f + cullVertPad,
                                       bw.centerXZ.y + extZ};
                    if (!detail::IsAabbVisibleInFrustum(bMin, bMax, frustumPlanes))
                        continue;

                    const float    dist  = std::hypot(cameraPos.x - bw.centerXZ.x, cameraPos.z - bw.centerXZ.y);
                    const float    scale = std::max({halfL, halfW, 0.1f});
                    const float    ratio = dist / scale;
                    const uint32_t tier  = (ratio < 2.5f) ? 0u : ((ratio < 5.5f) ? 1u : ((ratio < 11.f) ? 2u : 3u));

                    depthParams.breakingTiming[bi].w                                       = 7.f;
                    anomalyHoles.breakingHolesPosDir[anomalyHoles.breakingHoleCount]       = {bw.centerXZ.x, bw.centerXZ.y, dirX, dirZ};
                    anomalyHoles.breakingHolesExtents[anomalyHoles.breakingHoleCount]      = {halfL, halfW, 1.f, 0.f};
                    ++anomalyHoles.breakingHoleCount;
                    drawnRibbons.push_back({bi, tier});
                }
            };

            const auto enqueueOceanAnomalies = [&]() -> std::optional<aurora::FrameError> {
                if (bodyDraw.bodyType != WaterBodyType::OCEAN)
                    return {};

                for (const auto &drawn : drawnFunnels) {
                    auto meshR = WaterRenderAccess::ResolvePolarFunnelMesh(*this, context, dedup, drawn.tier);
                    if (const auto *error = std::get_if<aurora::FrameError>(&meshR))
                        return *error;
                    auto instR = WaterRenderAccess::ResolveIdentityInstanceBuffer(*this, context, dedup);
                    if (const auto *error = std::get_if<aurora::FrameError>(&instR))
                        return *error;

                    shared::WaterDepthParams wpDepth = depthParams;
                    wpDepth.anomalyMeta.x            = 1.f;
                    wpDepth.anomalyMeta.y            = static_cast<float>(drawn.index);
                    aurora::PassResourceBindings bindings(shared::GetWaterDepthPassReflection());
                    if (const auto err = detail::BindWaterDepthPass(wpDepth, depthResources, bindings))
                        return err;

                    pendingDepthDraws.push_back({makeDepthDraw(std::get<detail::ResolvedMeshBinding>(meshR),
                                                               std::get<aurora::RasterBufferRange>(instR), 1u),
                                                 std::move(bindings)});
                }

                for (const auto &drawn : drawnRibbons) {
                    auto meshR = WaterRenderAccess::ResolvePlungingRibbonMesh(*this, context, dedup, drawn.tier);
                    if (const auto *error = std::get_if<aurora::FrameError>(&meshR))
                        return *error;
                    auto instR = WaterRenderAccess::ResolveIdentityInstanceBuffer(*this, context, dedup);
                    if (const auto *error = std::get_if<aurora::FrameError>(&instR))
                        return *error;

                    shared::WaterDepthParams bwDepth = depthParams;
                    bwDepth.anomalyMeta.x            = 2.f;
                    bwDepth.anomalyMeta.y            = static_cast<float>(drawn.index);
                    aurora::PassResourceBindings bindings(shared::GetWaterDepthPassReflection());
                    if (const auto err = detail::BindWaterDepthPass(bwDepth, depthResources, bindings))
                        return err;

                    pendingDepthDraws.push_back({makeDepthDraw(std::get<detail::ResolvedMeshBinding>(meshR),
                                                               std::get<aurora::RasterBufferRange>(instR), 1u),
                                                 std::move(bindings)});
                }
                return {};
            };

            buckets.clear();
            const auto &geom = bodyDraw.geometry;
            if (geom.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
                float    bodyAmpSqSum = 0.f;
                uint32_t bodyActiveW  = 0u;
                for (uint32_t i = 0u; i < waveCount; ++i) {
                    const float amp = bodyDraw.gerstner.waves[i].amplitude;
                    if (amp > 1e-5f) {
                        bodyAmpSqSum += amp * amp;
                        ++bodyActiveW;
                    }
                }
                const float windSpeedRaw = std::hypot(frame.wind.x, frame.wind.z);
                float       bodyRms      = std::sqrt(0.5f * bodyAmpSqSum);
                if (bodyActiveW == 0u && windSpeedRaw > 0.25f)
                    bodyRms = std::clamp(0.035f * windSpeedRaw, 0.05f, 1.5f);
                const float cullVertPad = std::clamp(std::max(4.f, bodyRms * 5.f + bodyDraw.whirlpoolDrawdown + 2.f), 4.f,
                                                     std::max(4.f, geom.verticalBoundsPadding));
                const float xzPad       = std::min(cullVertPad, 6.f);
                prepareOceanAnomalies(cullVertPad);

                auto cullRes = WaterRenderAccess::BuildOceanMeshletDraw(
                    *this, context, viewContext, dedup, hizState, fftResult, depthResources, bodyDraw, bodyIdx, viewKey, cameraPos,
                    viewProj, frustumPlanes, displayVec, isPerspective, projScaleY, reverseDepth, cullVertPad, xzPad, anomalyHoles,
                    activeDepthShader, activeDepthAttrs, depthParams, pendingDepthDraws, buckets);
                if (const auto *error = std::get_if<aurora::FrameError>(&cullRes))
                    return *error;
                if (std::get<bool>(cullRes)) {
                    if (const auto err = enqueueOceanAnomalies())
                        return *err;
                    continue;
                }
            } else {
                const uint32_t nx      = std::clamp(geom.subdivX, 1u, 64u);
                const uint32_t nz      = std::clamp(geom.subdivZ, 1u, 64u);
                const float    centerX = geom.followCamera ? cameraPos.x : geom.centerOffset.x;
                const float    centerZ = geom.followCamera ? cameraPos.z : geom.centerOffset.z;
                detail::WaterTierBucket bucket;
                bucket.nx = nx;
                bucket.nz = nz;
                bucket.instances.push_back(WaterPatchInstance{
                    {centerX - geom.extentX * 0.5f, geom.elevation, centerZ - geom.extentZ * 0.5f, geom.extentX},
                    {geom.extentZ, 0.f, static_cast<float>(nx | (nz << 8u)), 1.f},
                });
                buckets.push_back(std::move(bucket));
            }

            for (const auto &bucket : buckets) {
                if (bucket.instances.empty())
                    continue;
                auto meshRes = WaterRenderAccess::ResolveUnitGridMesh(*this, context, dedup, bucket.nx, bucket.nz);
                if (const auto *error = std::get_if<aurora::FrameError>(&meshRes))
                    return *error;
                const auto &meshBinding = std::get<detail::ResolvedMeshBinding>(meshRes);
                if (meshBinding.indexCount == 0u)
                    continue;

                std::variant<aurora::FrameError, aurora::RasterBufferRange> instUploaded;
                if (geom.type != WaterGeometryType::INFINITE_OCEAN_MESH && !geom.followCamera && bucket.instances.size() == 1u) {
                    instUploaded = WaterRenderAccess::ResolveStaticInstanceBuffer(*this, context, dedup, bucket.instances[0]);
                } else {
                    instUploaded = context.Upload(std::as_bytes(std::span<const WaterPatchInstance>(bucket.instances)),
                                                  aurora::BufferUsageFlagBit::VERTEX);
                }
                if (const auto *error = std::get_if<aurora::FrameError>(&instUploaded))
                    return *error;

                aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                if (const auto err = detail::BindWaterDepthPass(depthParams, depthResources, depthBindings))
                    return *err;
                pendingDepthDraws.push_back({makeDepthDraw(meshBinding, std::get<aurora::RasterBufferRange>(instUploaded),
                                                           static_cast<uint32_t>(bucket.instances.size())),
                                             std::move(depthBindings)});
            }

            if (geom.type == WaterGeometryType::INFINITE_OCEAN_MESH) {
                if (const auto err = enqueueOceanAnomalies())
                    return *err;
            }
        }

        if (pendingDepthDraws.empty())
            return aurora::FrameOperationComplete{};

        return WaterRenderAccess::BuildSurfaceComposition(*this, context, viewContext, frame, caps, useTileLocalRead, hasSceneColor,
                                                          reverseDepth, compositeDebugMode, surfaceVarIdx, reactiveVarIdx, viewProj, invViewProj,
                                                          cameraPos, cameraVec, displayVec, depthPolicy, detailTexHandle, pendingDepthDraws);
    }

    void WaterRenderFeature::OnFrameCommitted(uint64_t sequence)
    {
        identityInstanceGpu.OnFrameCommitted(sequence);
        for (auto &[k, v] : oceanSeedGpuCache) {
            (void)k;
            v.OnFrameCommitted(sequence);
        }
        for (auto &[k, v] : staticInstanceCache) {
            (void)k;
            v.OnFrameCommitted(sequence);
        }
        for (auto &[k, v] : unitGridCache) {
            (void)k;
            v.OnFrameCommitted(sequence);
        }
        for (auto &[k, v] : customMeshGpuCache) {
            (void)k;
            v.OnFrameCommitted(sequence);
        }
        for (auto &m : polarFunnelGpu)
            m.OnFrameCommitted(sequence);
        for (auto &m : plungingRibbonGpu)
            m.OnFrameCommitted(sequence);

        if (pendingFftH0Seq.has_value() && (*pendingFftH0Seq == 0u || sequence >= *pendingFftH0Seq)) {
            if (pendingFftH0Key.has_value())
                fftH0Key = *pendingFftH0Key;
            pendingFftH0Key.reset();
            pendingFftH0Seq.reset();
            pendingFftH0GraphId = 0u;
        }
    }

    void WaterRenderFeature::OnFrameDiscarded(uint64_t sequence)
    {
        identityInstanceGpu.OnFrameDiscarded(sequence);
        for (auto &[k, v] : oceanSeedGpuCache) {
            (void)k;
            v.OnFrameDiscarded(sequence);
        }
        for (auto &[k, v] : staticInstanceCache) {
            (void)k;
            v.OnFrameDiscarded(sequence);
        }
        for (auto &[k, v] : unitGridCache) {
            (void)k;
            v.OnFrameDiscarded(sequence);
        }
        for (auto &[k, v] : customMeshGpuCache) {
            (void)k;
            v.OnFrameDiscarded(sequence);
        }
        for (auto &m : polarFunnelGpu)
            m.OnFrameDiscarded(sequence);
        for (auto &m : plungingRibbonGpu)
            m.OnFrameDiscarded(sequence);

        if (pendingFftH0Seq.has_value() && (*pendingFftH0Seq == 0u || sequence == *pendingFftH0Seq)) {
            pendingFftH0Key.reset();
            pendingFftH0Seq.reset();
            pendingFftH0GraphId = 0u;
        }
        detailImageUploadedGraph   = 0u;
        flowFallback.uploadedGraph = 0u;
        fftFallback.uploadedGraph  = 0u;
        sceneFallback.uploadedGraph = 0u;
    }

    void WaterRenderFeature::OnRetired()
    {
        shaders                  = {};
        depthShaders             = {};
        depthAttributesByVariant = {};
        surfaceShaders           = {};
        reactiveShaders          = {};
        flowSampler              = {};
        sceneColorSampler        = {};
        depthSampler             = {};
        detailImage              = {};
        detailImageSupported     = true;
        detailImageUploadedGraph = 0u;
        fftH0Image               = {};
        fftH0Supported           = true;
        fftH0Key                 = {};
        pendingFftH0Key.reset();
        pendingFftH0Seq.reset();
        pendingFftH0GraphId = 0u;
        flowFallback.Reset();
        fftFallback.Reset();
        sceneFallback.Reset();
        identityInstanceGpu.Reset();
        oceanSeedGpuCache.clear();
        staticInstanceCache.clear();
        oceanOctreeCache.clear();
        unitGridCache.clear();
        customMeshGpuCache.clear();
        for (auto &m : polarFunnelGpu)
            m.Reset();
        for (auto &m : plungingRibbonGpu)
            m.Reset();
        persistentBuffersSupported = true;
        backend                    = aurora::API::DEFAULT;
        preparedBackend            = false;
        buildTick                  = 0u;
    }
} // namespace sky::water
