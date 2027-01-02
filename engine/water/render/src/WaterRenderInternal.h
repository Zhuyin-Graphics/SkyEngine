//
// Created on 2026/12/29.
//

#pragma once

#include <water/render/WaterRenderFeature.h>

#include "WaterDepthPass.h"
#include "WaterFftHorizontalPass.h"
#include "WaterFftMipPass.h"
#include "WaterFftVerticalPass.h"
#include "WaterHiZPass.h"
#include "WaterMeshletCullPass.h"
#include "WaterSceneCopyPass.h"
#include "WaterSurfacePass.h"
#include <algorithm>
#include <array>
#include <aurora/renderer/PassResourceBindings.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>
#include <vector>

namespace sky::water::shared {
    // Dual-mode tile-local G-buffer slots declared in water/WaterSurface.slang (set 1, bindings 2..4).
    struct WaterSurfaceTileBindings {
        static constexpr aurora::ShaderResourceSlot<aurora::ShaderResourceType::INPUT_ATTACHMENT> gWaterClipDepth{1u, 2u};
        static constexpr aurora::ShaderResourceSlot<aurora::ShaderResourceType::INPUT_ATTACHMENT> gWaterSurfaceData{1u, 3u};
        static constexpr aurora::ShaderResourceSlot<aurora::ShaderResourceType::INPUT_ATTACHMENT> gWaterBodyAux{1u, 4u};
    };
} // namespace sky::water::shared

namespace sky::water::detail {
    inline constexpr float    kPi                       = 3.14159265359f;
    inline constexpr float    kGravity                  = 9.81f;
    inline constexpr uint32_t kFftSize                  = 256u;
    inline constexpr uint32_t kFftDerivMips             = 5u;
    inline constexpr uint32_t kHizMips                  = 5u;
    inline constexpr size_t   kMaxUnitGridCacheEntries  = 32u;
    inline constexpr size_t   kMaxCustomMeshGpuEntries  = 128u;
    inline constexpr size_t   kMaxStaticInstanceEntries = 64u;
    inline constexpr size_t   kMaxOceanSeedEntries      = 16u;
    inline constexpr size_t   kMaxOceanOctreeEntries    = 32u;

    inline Vector3 NormalizeSafe(Vector3 v, const Vector3 &fallback) noexcept
    {
        const float lenSq = v.x * v.x + v.y * v.y + v.z * v.z;
        if (!std::isfinite(lenSq) || lenSq <= 1e-8f)
            return fallback;
        const float inv = 1.f / std::sqrt(lenSq);
        return {v.x * inv, v.y * inv, v.z * inv};
    }

    inline uint32_t PrevPow2(uint32_t v) noexcept
    {
        uint32_t p = 1u;
        while ((p << 1u) <= v)
            p <<= 1u;
        return p;
    }

    inline uint32_t SelectOceanMeshletSubdiv(uint32_t requestedSubdiv) noexcept
    {
        return std::max(2u, std::clamp(requestedSubdiv / 2u, 2u, 32u) & ~1u);
    }

    inline uint64_t HashBytesFnv1a64(const void *data, size_t size, uint64_t seed = 14695981039346656037ull) noexcept
    {
        const auto *bytes = static_cast<const uint8_t *>(data);
        uint64_t    hash  = seed;
        for (size_t i = 0u; i < size; ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }
        return hash;
    }

    inline uint64_t HashCustomMeshPatch(const WaterMeshPatch &patch) noexcept
    {
        const uint64_t vCount = static_cast<uint64_t>(patch.vertices.size());
        const uint64_t iCount = static_cast<uint64_t>(patch.indices.size());
        uint64_t       hash   = HashBytesFnv1a64(&vCount, sizeof(vCount));
        hash                  = HashBytesFnv1a64(&iCount, sizeof(iCount), hash);
        if (!patch.vertices.empty()) {
            hash = HashBytesFnv1a64(patch.vertices.data(), patch.vertices.size() * sizeof(WaterMeshVertex), hash);
        }
        if (!patch.indices.empty()) {
            hash = HashBytesFnv1a64(patch.indices.data(), patch.indices.size() * sizeof(uint32_t), hash);
        }
        return hash == 0u ? 1u : hash;
    }

    inline uint64_t MakeViewKey(aurora::ViewId viewId, aurora::ViewportId outputId) noexcept
    {
        const std::array<uint32_t, 4> words = {{viewId.index, viewId.generation, outputId.index, outputId.generation}};
        return HashBytesFnv1a64(words.data(), sizeof(words));
    }

    inline uint64_t MakeViewBodyKey(uint64_t viewKey, uint32_t bodyIdx) noexcept
    {
        const std::array<uint64_t, 2> words = {{viewKey, static_cast<uint64_t>(bodyIdx)}};
        return HashBytesFnv1a64(words.data(), sizeof(words));
    }

    inline Matrix4 ComputeNormalMatrix(const Matrix4 &m) noexcept
    {
        const Vector3 mr0{m.v[0], m.v[4], m.v[8]};
        const Vector3 mr1{m.v[1], m.v[5], m.v[9]};
        const Vector3 mr2{m.v[2], m.v[6], m.v[10]};
        const Vector3 cr0 = mr1.Cross(mr2);
        const Vector3 cr1 = mr2.Cross(mr0);
        const Vector3 cr2 = mr0.Cross(mr1);
        const float   det = mr0.Dot(cr0);
        const float   s   = (det < 0.f) ? -1.f : 1.f;

        Matrix4 nm = aurora::RenderIdentityMatrix();
        nm.v[0]    = cr0.x * s;
        nm.v[4]    = cr0.y * s;
        nm.v[8]    = cr0.z * s;
        nm.v[1]    = cr1.x * s;
        nm.v[5]    = cr1.y * s;
        nm.v[9]    = cr1.z * s;
        nm.v[2]    = cr2.x * s;
        nm.v[6]    = cr2.y * s;
        nm.v[10]   = cr2.z * s;
        return nm;
    }

    struct WaterDetailMipChain {
        std::vector<uint8_t>    stagingBytes;
        std::array<uint64_t, 9> mipOffsets{};
        std::array<uint32_t, 9> mipExtents{};
    };

    struct TemplateMeshCpu {
        std::vector<WaterMeshVertex> vertices;
        std::vector<uint16_t>        indices;
        uint64_t                     meshHash = 0u;
    };

    struct ResolvedMeshBinding {
        aurora::RasterBufferRange vbRange;
        aurora::RasterBufferRange ibRange;
        aurora::IndexType         indexType  = aurora::IndexType::U16;
        uint32_t                  indexCount = 0u;
    };

    struct BuildBufferDedupEntry {
        uint64_t                  hash = 0u;
        uint64_t                  size = 0u;
        aurora::RasterBufferRange range{};
    };

    using BuildBufferDedupMap = std::unordered_map<const aurora::StagedPersistentBuffer *, BuildBufferDedupEntry>;

    struct WaterFftPassResult {
        std::array<aurora::GraphImageHandle, 3> disp{};
        std::array<aurora::GraphImageHandle, 3> deriv{};
        OceanFftResolvedParams                  params{};
        bool                                    active = false;
    };

    struct WaterHiZState {
        bool                     built   = false;
        bool                     ready   = false;
        uint32_t                 width   = 1u;
        uint32_t                 height  = 1u;
        aurora::GraphImageHandle texture{};
    };

    struct WaterDepthPassResources {
        aurora::GraphImageHandle                sceneDepth{};
        aurora::GraphImageHandle                flowMap{};
        aurora::SamplerHandle                   flowSampler{};
        aurora::SamplerHandle                   depthSampler{};
        aurora::GraphImageHandle                detailTex{};
        std::array<aurora::GraphImageHandle, 3> fftDisp{};
        std::array<aurora::GraphImageHandle, 3> fftDeriv{};
    };

    struct PendingDepthDraw {
        aurora::RasterDraw           draw;
        aurora::PassResourceBindings bindings;
    };

    struct WaterTierBucket {
        uint32_t                        nx = 0u;
        uint32_t                        nz = 0u;
        std::vector<WaterPatchInstance> instances;
    };

    struct WaterAnomalyHoles {
        std::array<Vector4, WaterStateLimits::MAX_OCEAN_WHIRLPOOLS>     whirlpoolHoles{};
        uint32_t                                                        whirlpoolHoleCount = 0u;
        std::array<Vector4, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES> breakingHolesPosDir{};
        std::array<Vector4, WaterStateLimits::MAX_OCEAN_BREAKING_WAVES> breakingHolesExtents{};
        uint32_t                                                        breakingHoleCount = 0u;
    };

    const WaterDetailMipChain &GetWaterDetailMipChain256();
    const TemplateMeshCpu     &GetPolarFunnelTemplateCpu(uint32_t tier);
    const TemplateMeshCpu     &GetPlungingRibbonTemplateCpu(uint32_t tier);

    bool IsAabbVisibleInFrustum(const Vector3 &bMin, const Vector3 &bMax, const std::array<Vector4, 6> &planes) noexcept;
    bool IsMeshletInsideAnyWhirlpoolHole(
        float mMinX, float mMinZ, float mMaxX, float mMaxZ, float xzPad, std::span<const Vector4> holes) noexcept;
    bool IsMeshletInsideAnyBreakingHole(float                    mMinX,
                                        float                    mMinZ,
                                        float                    mMaxX,
                                        float                    mMaxZ,
                                        float                    xzPad,
                                        std::span<const Vector4> posDirs,
                                        std::span<const Vector4> extents) noexcept;

    void                              FillDepthAnomalyParams(shared::WaterDepthParams  &depthParams,
                                                             const WaterRenderBodyDraw &bodyDraw,
                                                             double                     wavePhaseSeconds) noexcept;
    std::optional<aurora::FrameError> BuildDepthAttributes(const aurora::ShaderReflection               &reflection,
                                                           std::array<aurora::RasterVertexAttribute, 4> &outAttrs);
    std::optional<aurora::FrameError> BindWaterDepthPass(const shared::WaterDepthParams &params,
                                                         const WaterDepthPassResources  &resources,
                                                         aurora::PassResourceBindings   &outBindings);
    void                              ResolveWaterLighting(const aurora::SceneStageViewContext &stage,
                                                           const Vector3                       &cameraPos,
                                                           Vector4                             &outSunDirAndIntensity,
                                                           Vector4                             &outSunColorAndHasScene,
                                                           Vector4                             &outSkyZenithAndAmbient,
                                                           Vector4                             &outSkyHorizonAndTime,
                                                           bool                                 hasSceneColor,
                                                           double                               wavePhaseSeconds);
} // namespace sky::water::detail

namespace sky::water {
    // Internal coordinator-thread friend bridge across the split water render units.
    struct WaterRenderAccess {
        // WaterProceduralAssets.cpp
        static std::variant<aurora::FrameError, aurora::GraphImageHandle>
        CreateFallback1x1(aurora::FrameGraphBuildContext &context, const char *label, aurora::ClearValue clearColor);

        static std::variant<aurora::FrameError, aurora::GraphImageHandle>
        EnsurePersistentColor1x1(aurora::FrameGraphBuildContext         &context,
                                 WaterRenderFeature::PersistentColor1x1 &slot,
                                 const char                             *label,
                                 std::array<uint8_t, 4>                  rgba8,
                                 aurora::ClearValue                      clearColor);

        static std::variant<aurora::FrameError, aurora::GraphImageHandle>
        EnsureDetailTexture(WaterRenderFeature &feature, aurora::FrameGraphBuildContext &context);

        static std::variant<aurora::FrameError, aurora::RasterBufferRange>
        UploadWaterBuffer(aurora::FrameGraphBuildContext &context,
                          bool                           &persistentBuffersSupported,
                          aurora::StagedPersistentBuffer &slot,
                          detail::BuildBufferDedupMap    &dedup,
                          std::span<const std::byte>      data,
                          aurora::BufferUsageFlags        usage,
                          aurora::CopyBufferState         finalState,
                          uint64_t                        contentHash,
                          const char                     *debugName,
                          const char                     *copyLabel,
                          uint64_t                        minCapacity = 0u);

        static std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
        UploadWaterMesh(aurora::FrameGraphBuildContext        &context,
                        bool                                  &persistentBuffersSupported,
                        WaterRenderFeature::PersistentMeshGpu &entry,
                        detail::BuildBufferDedupMap           &dedup,
                        std::span<const std::byte>             vertexData,
                        uint32_t                               vertexCount,
                        std::span<const std::byte>             indexData,
                        uint32_t                               indexCount,
                        aurora::IndexType                      indexType,
                        uint64_t                               meshHash,
                        const char                            *vbLabel,
                        const char                            *ibLabel);

        static std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
        ResolveUnitGridMesh(WaterRenderFeature             &feature,
                            aurora::FrameGraphBuildContext &context,
                            detail::BuildBufferDedupMap    &dedup,
                            uint32_t                        nx,
                            uint32_t                        nz);

        static std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
        ResolveCustomMeshGpu(WaterRenderFeature             &feature,
                             aurora::FrameGraphBuildContext &context,
                             detail::BuildBufferDedupMap    &dedup,
                             uint64_t                        customMeshKey,
                             const WaterMeshPatch           &patch);

        static std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
        ResolvePolarFunnelMesh(WaterRenderFeature             &feature,
                               aurora::FrameGraphBuildContext &context,
                               detail::BuildBufferDedupMap    &dedup,
                               uint32_t                        tier);

        static std::variant<aurora::FrameError, detail::ResolvedMeshBinding>
        ResolvePlungingRibbonMesh(WaterRenderFeature             &feature,
                                  aurora::FrameGraphBuildContext &context,
                                  detail::BuildBufferDedupMap    &dedup,
                                  uint32_t                        tier);

        static std::variant<aurora::FrameError, aurora::RasterBufferRange>
        ResolveIdentityInstanceBuffer(WaterRenderFeature             &feature,
                                      aurora::FrameGraphBuildContext &context,
                                      detail::BuildBufferDedupMap    &dedup);

        static std::variant<aurora::FrameError, aurora::RasterBufferRange>
        ResolveStaticInstanceBuffer(WaterRenderFeature             &feature,
                                    aurora::FrameGraphBuildContext &context,
                                    detail::BuildBufferDedupMap    &dedup,
                                    const WaterPatchInstance       &inst);

        // WaterFftPass.cpp
        static std::variant<aurora::FrameError, detail::WaterFftPassResult>
        BuildFftPasses(WaterRenderFeature             &feature,
                       aurora::FrameGraphBuildContext &context,
                       const WaterRenderFrame         &frame);

        // WaterMeshletCuller.cpp
        static std::variant<aurora::FrameError, bool>
        EnsureHiZPyramid(WaterRenderFeature                  &feature,
                         aurora::FrameGraphBuildContext      &context,
                         const aurora::SceneStageViewContext &stage,
                         bool                                 reverseDepth,
                         detail::WaterHiZState               &hizState);

        static std::variant<aurora::FrameError, bool>
        BuildOceanMeshletDraw(WaterRenderFeature                                &feature,
                              aurora::FrameGraphBuildContext                    &context,
                              const aurora::SceneStageViewContext               &stage,
                              detail::BuildBufferDedupMap                       &dedup,
                              detail::WaterHiZState                             &hizState,
                              const detail::WaterFftPassResult                  &fftResult,
                              const detail::WaterDepthPassResources             &depthResources,
                              const WaterRenderBodyDraw                         &bodyDraw,
                              uint32_t                                           bodyIdx,
                              uint64_t                                           viewKey,
                              const Vector3                                     &cameraPos,
                              const Matrix4                                     &viewProj,
                              const std::array<Vector4, 6>                      &frustumPlanes,
                              const Vector4                                     &displayVec,
                              bool                                               isPerspective,
                              float                                              projScaleY,
                              bool                                               reverseDepth,
                              float                                              cullVertPad,
                              float                                              xzPad,
                              const detail::WaterAnomalyHoles                   &anomalyHoles,
                              aurora::ShaderHandle                               activeDepthShader,
                              std::span<const aurora::RasterVertexAttribute>     activeDepthAttrs,
                              shared::WaterDepthParams                          &depthParams,
                              std::vector<detail::PendingDepthDraw>             &pendingDepthDraws,
                              std::vector<detail::WaterTierBucket>              &outFallbackBuckets);

        // WaterSurfacePass.cpp
        static aurora::FrameOperationResult
        BuildSurfaceComposition(WaterRenderFeature                    &feature,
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
                                std::vector<detail::PendingDepthDraw> &pendingDepthDraws);
    };
} // namespace sky::water
