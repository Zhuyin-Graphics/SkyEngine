//
// Created on 2026/12/29.
//

#include "WaterRenderInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <water/geometry/InfiniteOceanGeometry.h>

namespace sky::water {
    namespace {
        void AddToBucket(std::vector<detail::WaterTierBucket> &buckets,
                         uint32_t                              bNx,
                         uint32_t                              bNz,
                         const WaterPatchInstance             &inst)
        {
            for (auto &b : buckets) {
                if (b.nx == bNx && b.nz == bNz) {
                    b.instances.push_back(inst);
                    return;
                }
            }
            detail::WaterTierBucket next;
            next.nx = bNx;
            next.nz = bNz;
            next.instances.push_back(inst);
            buckets.push_back(std::move(next));
        }

        template <class MapT, class KeyT>
        void EvictCacheIfFull(MapT &cache, size_t maxEntries, const KeyT &incomingKey, uint64_t currentTick)
        {
            if (cache.size() < maxEntries || cache.contains(incomingKey))
                return;
            std::erase_if(cache, [&](const auto &entry) { return entry.second.lastUsedSeq < currentTick; });
            if (cache.size() >= maxEntries && !cache.empty())
                cache.erase(cache.begin());
        }
    } // namespace

    namespace detail {
        bool IsAabbVisibleInFrustum(const Vector3 &bMin, const Vector3 &bMax, const std::array<Vector4, 6> &planes) noexcept
        {
            for (const auto &p : planes) {
                const float px = (p.x >= 0.f) ? bMax.x : bMin.x;
                const float py = (p.y >= 0.f) ? bMax.y : bMin.y;
                const float pz = (p.z >= 0.f) ? bMax.z : bMin.z;
                if (p.x * px + p.y * py + p.z * pz + p.w < 0.f)
                    return false;
            }
            return true;
        }

        bool IsMeshletInsideAnyWhirlpoolHole(float                    mMinX,
                                             float                    mMinZ,
                                             float                    mMaxX,
                                             float                    mMaxZ,
                                             float                    xzPad,
                                             std::span<const Vector4> holes) noexcept
        {
            for (const auto &hole : holes) {
                if (hole.w <= 0.5f)
                    continue;
                const float innerR = hole.z - xzPad;
                if (innerR <= 0.f)
                    continue;
                const float innerRSq = innerR * innerR;
                const float dx0      = mMinX - hole.x;
                const float dx1      = mMaxX - hole.x;
                const float dz0      = mMinZ - hole.y;
                const float dz1      = mMaxZ - hole.y;
                if ((dx0 * dx0 + dz0 * dz0) < innerRSq && (dx1 * dx1 + dz0 * dz0) < innerRSq &&
                    (dx0 * dx0 + dz1 * dz1) < innerRSq && (dx1 * dx1 + dz1 * dz1) < innerRSq) {
                    return true;
                }
            }
            return false;
        }

        bool IsMeshletInsideAnyBreakingHole(float                    mMinX,
                                            float                    mMinZ,
                                            float                    mMaxX,
                                            float                    mMaxZ,
                                            float                    xzPad,
                                            std::span<const Vector4> posDirs,
                                            std::span<const Vector4> extents) noexcept
        {
            const size_t count = std::min(posDirs.size(), extents.size());
            for (size_t i = 0u; i < count; ++i) {
                const auto &ext = extents[i];
                if (ext.z <= 0.5f)
                    continue;
                const float innerL = ext.x - xzPad;
                const float innerW = ext.y - xzPad;
                if (innerL <= 0.f || innerW <= 0.f)
                    continue;
                const auto &pd     = posDirs[i];
                const float dLenSq = pd.z * pd.z + pd.w * pd.w;
                const float invLen = dLenSq > 1e-8f ? (1.f / std::sqrt(dLenSq)) : 0.f;
                const float dirX   = dLenSq > 1e-8f ? pd.z * invLen : 1.f;
                const float dirZ   = dLenSq > 1e-8f ? pd.w * invLen : 0.f;
                const float rightX = -dirZ;
                const float rightZ = dirX;
                const auto  inside = [&](float x, float z) noexcept {
                    const float rx = x - pd.x;
                    const float rz = z - pd.y;
                    return std::abs(rx * rightX + rz * rightZ) < innerL && std::abs(rx * dirX + rz * dirZ) < innerW;
                };
                if (inside(mMinX, mMinZ) && inside(mMaxX, mMinZ) && inside(mMinX, mMaxZ) && inside(mMaxX, mMaxZ))
                    return true;
            }
            return false;
        }
    } // namespace detail

    std::variant<aurora::FrameError, bool>
    WaterRenderAccess::EnsureHiZPyramid(WaterRenderFeature                  &feature,
                                        aurora::FrameGraphBuildContext      &context,
                                        const aurora::SceneStageViewContext &stage,
                                        bool                                 reverseDepth,
                                        detail::WaterHiZState               &hizState)
    {
        if (hizState.built)
            return hizState.ready;
        hizState.built = true;

        if (!stage.depth.graph || stage.extent.width < 16u || stage.extent.height < 16u) {
            auto fb = CreateFallback1x1(context, "water.hiz.fallback", aurora::ClearValue{reverseDepth ? 0.f : 1.f, 0.f, 0.f, 0.f});
            if (const auto *error = std::get_if<aurora::FrameError>(&fb))
                return *error;
            hizState.texture = std::get<aurora::GraphImageHandle>(fb);
            hizState.ready   = false;
            return false;
        }

        hizState.width  = detail::PrevPow2(std::clamp(stage.extent.width / 4u, 16u, 256u));
        hizState.height = detail::PrevPow2(std::clamp(stage.extent.height / 4u, 16u, 128u));

        aurora::Image::Descriptor hizDesc;
        hizDesc.format    = aurora::PixelFormat::R32_SFLOAT;
        hizDesc.extent    = {hizState.width, hizState.height, 1u};
        hizDesc.mipLevels = detail::kHizMips;
        hizDesc.usage     = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
        auto hizRes       = context.CreateImage(hizDesc);
        if (const auto *error = std::get_if<aurora::FrameError>(&hizRes))
            return *error;
        hizState.texture = std::get<aurora::GraphImageHandle>(hizRes);

        shared::WaterHiZParams hizParams{};
        hizParams.dimsAndMode = {static_cast<float>(stage.extent.width), static_cast<float>(stage.extent.height),
                                 static_cast<float>(hizState.width), static_cast<float>(hizState.height)};
        hizParams.flags       = {reverseDepth ? 1.f : 0.f, 0.f, 0.f, 0.f};
        auto hizUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&hizParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
        if (const auto *error = std::get_if<aurora::FrameError>(&hizUni))
            return *error;
        const auto                    hizUniRange = std::get<aurora::RasterUniformBinding>(hizUni).range;
        const aurora::RasterImageView mip0View{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};

        aurora::FrameComputePass basePass;
        basePass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::HIZ_BASE)];
        basePass.dispatch     = aurora::CmdDispatch{hizState.width / 8u, hizState.height / 8u, 1u};
        basePass.profileLabel = "water.hiz.base";
        aurora::ComputeBindingDraft bDraft;
        bDraft.buffers.push_back({1u, 0u, hizUniRange, 0u, aurora::FrameAccessMode::READ});
        bDraft.images.push_back({1u, 1u, stage.depth, mip0View, aurora::FrameAccessMode::READ});
        bDraft.images.push_back({1u, 3u, hizState.texture, mip0View, aurora::FrameAccessMode::WRITE});
        bDraft.samplers.push_back({1u, 8u, feature.depthSampler});
        if (auto bound = aurora::SetComputeBindings(basePass, std::move(bDraft)); std::holds_alternative<aurora::FrameError>(bound))
            return std::get<aurora::FrameError>(bound);
        if (auto dispatched = context.Compute(std::move(basePass)); std::holds_alternative<aurora::FrameError>(dispatched))
            return std::get<aurora::FrameError>(dispatched);

        aurora::FrameComputePass mipPass;
        mipPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::HIZ_MIP)];
        mipPass.dispatch     = aurora::CmdDispatch{hizState.width / 16u, hizState.height / 16u, 1u};
        mipPass.profileLabel = "water.hiz.mip";
        aurora::ComputeBindingDraft mDraft;
        mDraft.buffers.push_back({1u, 0u, hizUniRange, 0u, aurora::FrameAccessMode::READ});
        mDraft.images.push_back({1u, 2u, hizState.texture, mip0View, aurora::FrameAccessMode::READ});
        for (uint32_t mip = 1u; mip < detail::kHizMips; ++mip) {
            const aurora::RasterImageView dstView{aurora::ImageViewType::VIEW_2D, mip, 1u, 0u, 1u};
            mDraft.images.push_back({1u, 3u + mip, hizState.texture, dstView, aurora::FrameAccessMode::WRITE});
        }
        if (auto bound = aurora::SetComputeBindings(mipPass, std::move(mDraft)); std::holds_alternative<aurora::FrameError>(bound))
            return std::get<aurora::FrameError>(bound);
        if (auto dispatched = context.Compute(std::move(mipPass)); std::holds_alternative<aurora::FrameError>(dispatched))
            return std::get<aurora::FrameError>(dispatched);

        hizState.ready = true;
        return true;
    }

    std::variant<aurora::FrameError, bool>
    WaterRenderAccess::BuildOceanMeshletDraw(WaterRenderFeature                            &feature,
                                             aurora::FrameGraphBuildContext                &context,
                                             const aurora::SceneStageViewContext           &stage,
                                             detail::BuildBufferDedupMap                   &dedup,
                                             detail::WaterHiZState                         &hizState,
                                             const detail::WaterFftPassResult              &fftResult,
                                             const detail::WaterDepthPassResources         &depthResources,
                                             const WaterRenderBodyDraw                     &bodyDraw,
                                             uint32_t                                       bodyIdx,
                                             uint64_t                                       viewKey,
                                             const Vector3                                 &cameraPos,
                                             const Matrix4                                 &viewProj,
                                             const std::array<Vector4, 6>                  &frustumPlanes,
                                             const Vector4                                 &displayVec,
                                             bool                                           isPerspective,
                                             float                                          projScaleY,
                                             bool                                           reverseDepth,
                                             float                                          cullVertPad,
                                             float                                          xzPad,
                                             const detail::WaterAnomalyHoles               &anomalyHoles,
                                             aurora::ShaderHandle                           activeDepthShader,
                                             std::span<const aurora::RasterVertexAttribute> activeDepthAttrs,
                                             shared::WaterDepthParams                      &depthParams,
                                             std::vector<detail::PendingDepthDraw>         &pendingDepthDraws,
                                             std::vector<detail::WaterTierBucket>          &outFallbackBuckets)
    {
        const auto    &geom            = bodyDraw.geometry;
        const uint32_t meshletSubdiv   = detail::SelectOceanMeshletSubdiv(geom.subdivX);
        const uint32_t effectiveSubdiv = meshletSubdiv * 2u;
        const uint32_t baseLod         = std::clamp(geom.lodLevels, 1u, 10u);

        InfiniteOceanMeshSettings s;
        s.worldExtent       = std::clamp(std::max(geom.extentX, geom.extentZ), 16.f, 1000000.f);
        s.lodLevels         = isPerspective ? 10u : baseLod;
        s.patchSubdivisions = effectiveSubdiv;
        s.lodSplitRatio     = std::clamp(geom.lodSplitRatio, 0.5f, 16.f);
        s.followCameraXZ    = geom.followCamera;

        OceanScreenSpaceLod ssLod;
        ssLod.projScaleY       = projScaleY;
        ssLod.targetEdgePixels = 8.0f;
        ssLod.effectiveSubdiv  = effectiveSubdiv;
        ssLod.minNodeSize      = 2.0f;
        ssLod.maxSplitRatio    = 2.8f;
        ssLod.splitExponent    = 0.74f;
        ssLod.maxActiveLeaves  = 512u;

        depthParams.bodyMeta.z = isPerspective ? ResolveOceanSplitScale(ssLod, s.lodSplitRatio) : 0.f;
        depthParams.bodyMeta.w = isPerspective ? ssLod.splitExponent : 1.f;

        const Vector3 boundsMin{geom.centerOffset.x - geom.extentX * 0.5f, geom.elevation, geom.centerOffset.z - geom.extentZ * 0.5f};
        const Vector3 boundsMax{geom.centerOffset.x + geom.extentX * 0.5f, geom.elevation, geom.centerOffset.z + geom.extentZ * 0.5f};

        const uint64_t viewBodyKey = detail::MakeViewBodyKey(viewKey, bodyIdx);
        EvictCacheIfFull(feature.oceanOctreeCache, detail::kMaxOceanOctreeEntries, viewBodyKey, feature.buildTick);
        auto &octEntry       = feature.oceanOctreeCache[viewBodyKey];
        octEntry.lastUsedSeq = feature.buildTick;

        WaterRenderFeature::OceanOctreeCacheKey nextOctKey;
        nextOctKey.valid         = true;
        nextOctKey.viewKey       = viewKey;
        nextOctKey.bodyIdx       = bodyIdx;
        nextOctKey.centerOffsetX = geom.centerOffset.x;
        nextOctKey.centerOffsetZ = geom.centerOffset.z;
        nextOctKey.elevation     = geom.elevation;
        nextOctKey.extentX       = geom.extentX;
        nextOctKey.extentZ       = geom.extentZ;
        nextOctKey.lodLevels     = s.lodLevels;
        nextOctKey.meshletSubdiv = meshletSubdiv;
        nextOctKey.lodSplitRatio = s.lodSplitRatio;
        nextOctKey.followCamera  = s.followCameraXZ;
        nextOctKey.cullVertPad   = cullVertPad;
        nextOctKey.projScaleY    = projScaleY;
        nextOctKey.cameraPos     = cameraPos;
        std::memcpy(nextOctKey.viewProj.data(), viewProj.v, sizeof(float) * 16u);

        if (!octEntry.key.Matches(nextOctKey)) {
            const auto octNodes =
                InfiniteOceanGeometry(s).BuildOctreeNodes(cameraPos, boundsMin, boundsMax, &viewProj, cullVertPad, &ssLod);
            octEntry.seeds.clear();
            octEntry.seeds.reserve(octNodes.size());
            for (const auto &node : octNodes) {
                const uint32_t packedMask = (static_cast<uint32_t>(node.edgeStitchMask) & 0xFu) |
                                            ((static_cast<uint32_t>(node.finerNeighborMask) & 0xFu) << 4u);
                const float minX = node.center.x - node.size * 0.5f;
                const float minZ = node.center.z - node.size * 0.5f;
                octEntry.seeds.push_back(WaterPatchInstance{
                    {minX, geom.elevation, minZ, node.size},
                    {static_cast<float>(packedMask), 0.f, 0.f, 0.f},
                });
            }
            if (octEntry.seeds.empty()) {
                octEntry.seedHash = 0u;
            } else {
                const uint64_t h  = detail::HashBytesFnv1a64(octEntry.seeds.data(), octEntry.seeds.size() * sizeof(WaterPatchInstance));
                octEntry.seedHash = h != 0u ? h : 1u;
            }
            octEntry.key      = nextOctKey;
        }

        const uint32_t seedCount = static_cast<uint32_t>(octEntry.seeds.size());
        if (seedCount > 0u) {
            const uint32_t     maxOutMeshlets  = seedCount * 4u;
            const uint64_t     outMeshletBytes = static_cast<uint64_t>(maxOutMeshlets) * sizeof(WaterPatchInstance);
            constexpr uint64_t kIndBytes       = sizeof(aurora::CmdDrawIndexed);

            aurora::Buffer::Descriptor meshletBufDesc;
            meshletBufDesc.size   = outMeshletBytes;
            meshletBufDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::VERTEX;
            meshletBufDesc.memory = aurora::MemoryType::GPU_ONLY;
            auto outMeshletRes    = context.CreateBuffer(meshletBufDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&outMeshletRes);
                error && error->code != aurora::FrameErrorCode::UNSUPPORTED) {
                return *error;
            }

            if (const auto *outMeshletBuf = std::get_if<aurora::GraphBufferHandle>(&outMeshletRes)) {
                aurora::Buffer::Descriptor indDesc;
                indDesc.size   = kIndBytes;
                indDesc.usage  = aurora::BufferUsageFlagBit::STORAGE | aurora::BufferUsageFlagBit::INDIRECT;
                indDesc.memory = aurora::MemoryType::GPU_ONLY;
                auto indRes    = context.CreateBuffer(indDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&indRes))
                    return *error;
                const auto indirectBuf = std::get<aurora::GraphBufferHandle>(indRes);

                auto gridRes = ResolveUnitGridMesh(feature, context, dedup, meshletSubdiv, meshletSubdiv);
                if (const auto *error = std::get_if<aurora::FrameError>(&gridRes))
                    return *error;
                const auto &gridBinding = std::get<detail::ResolvedMeshBinding>(gridRes);

                auto hizOk = EnsureHiZPyramid(feature, context, stage, reverseDepth, hizState);
                if (const auto *error = std::get_if<aurora::FrameError>(&hizOk))
                    return *error;
                const bool useHiz = std::get<bool>(hizOk);

                EvictCacheIfFull(feature.oceanSeedGpuCache, detail::kMaxOceanSeedEntries, viewBodyKey, feature.buildTick);
                auto &seedSlot       = feature.oceanSeedGpuCache[viewBodyKey];
                seedSlot.lastUsedSeq = feature.buildTick;
                constexpr uint64_t kSeedMinCapacity = 1024ull * sizeof(WaterPatchInstance);
                auto               seedRangeRes     = UploadWaterBuffer(
                    context, feature.persistentBuffersSupported, seedSlot.buffer, dedup,
                    std::as_bytes(std::span<const WaterPatchInstance>(octEntry.seeds)), aurora::BufferUsageFlagBit::STORAGE,
                    aurora::CopyBufferState::SHADER_READ, octEntry.seedHash, "water.ocean.seeds", "water.ocean.seed.upload",
                    kSeedMinCapacity);
                if (const auto *error = std::get_if<aurora::FrameError>(&seedRangeRes))
                    return *error;
                const auto seedRange = std::get<aurora::RasterBufferRange>(seedRangeRes);

                const bool                     bodyUsesFft = fftResult.active && (bodyDraw.bodyType == WaterBodyType::OCEAN);
                shared::WaterMeshletCullParams cParams{};
                cParams.viewProjection = viewProj;
                for (uint32_t i = 0u; i < 6u; ++i)
                    cParams.frustumPlanes[i] = frustumPlanes[i];
                cParams.cameraAndCounts   = {cameraPos.x, cameraPos.y, cameraPos.z, static_cast<float>(seedCount)};
                cParams.boundsAndSettings = {cullVertPad, xzPad, static_cast<float>(meshletSubdiv), static_cast<float>(maxOutMeshlets)};
                cParams.hizInfo           = {static_cast<float>(hizState.width), static_cast<float>(hizState.height),
                                             static_cast<float>(detail::kHizMips - 1u), reverseDepth ? 1.f : 0.f};
                cParams.displayAndFft     = {displayVec.z,
                                             fftResult.active ? (1.f / fftResult.params.cascadeLengths[0]) : 0.f,
                                             fftResult.active ? (1.f / fftResult.params.cascadeLengths[1]) : 0.f,
                                             fftResult.active ? (1.f / fftResult.params.cascadeLengths[2]) : 0.f};
                cParams.indirectAndFlags  = {static_cast<float>(gridBinding.indexCount), bodyUsesFft ? 1.f : 0.f, useHiz ? 1.f : 0.f,
                                             static_cast<float>(anomalyHoles.whirlpoolHoleCount)};
                for (uint32_t hi = 0u; hi < WaterStateLimits::MAX_OCEAN_WHIRLPOOLS; ++hi)
                    cParams.whirlpoolHoles[hi] = anomalyHoles.whirlpoolHoles[hi];
                for (uint32_t bh = 0u; bh < WaterStateLimits::MAX_OCEAN_BREAKING_WAVES; ++bh) {
                    cParams.breakingHolesPosDir[bh]  = anomalyHoles.breakingHolesPosDir[bh];
                    cParams.breakingHolesExtents[bh] = anomalyHoles.breakingHolesExtents[bh];
                }
                cParams.anomalyHoleCounts = {static_cast<float>(anomalyHoles.whirlpoolHoleCount),
                                             static_cast<float>(anomalyHoles.breakingHoleCount), 0.f, 0.f};

                auto cullUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&cParams, 1}),
                                                    aurora::ShaderResourceType::UNIFORM_BUFFER);
                if (const auto *error = std::get_if<aurora::FrameError>(&cullUni))
                    return *error;
                const auto cullUniRange = std::get<aurora::RasterUniformBinding>(cullUni).range;

                aurora::FrameComputePass initPass;
                initPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::MESHLET_INIT)];
                initPass.dispatch     = aurora::CmdDispatch{1u, 1u, 1u};
                initPass.profileLabel = "water.meshlet.init";
                aurora::ComputeBindingDraft iDraft;
                iDraft.buffers.push_back({1u, 0u, cullUniRange, 0u, aurora::FrameAccessMode::READ});
                iDraft.buffers.push_back({1u, 8u, {indirectBuf, 0u, kIndBytes}, 0u, aurora::FrameAccessMode::WRITE});
                if (auto bound = aurora::SetComputeBindings(initPass, std::move(iDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return std::get<aurora::FrameError>(bound);
                if (auto dispatched = context.Compute(std::move(initPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                    return std::get<aurora::FrameError>(dispatched);

                const aurora::RasterImageView hizAllMips{aurora::ImageViewType::VIEW_2D, 0u, useHiz ? detail::kHizMips : 1u, 0u, 1u};
                const aurora::RasterImageView fftView{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};
                aurora::FrameComputePass      cullPass;
                cullPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::MESHLET_CULL)];
                cullPass.dispatch     = aurora::CmdDispatch{(maxOutMeshlets + 63u) / 64u, 1u, 1u};
                cullPass.profileLabel = "water.meshlet.cull";
                aurora::ComputeBindingDraft cDraft;
                cDraft.buffers.push_back({1u, 0u, cullUniRange, 0u, aurora::FrameAccessMode::READ});
                cDraft.buffers.push_back({1u, 1u, seedRange, 0u, aurora::FrameAccessMode::READ});
                cDraft.images.push_back({1u, 2u, hizState.texture, hizAllMips, aurora::FrameAccessMode::READ});
                cDraft.images.push_back({1u, 3u, fftResult.disp[0], fftView, aurora::FrameAccessMode::READ});
                cDraft.samplers.push_back({1u, 6u, feature.flowSampler});
                cDraft.buffers.push_back({1u, 7u, {*outMeshletBuf, 0u, outMeshletBytes}, 0u, aurora::FrameAccessMode::WRITE});
                cDraft.buffers.push_back({1u, 8u, {indirectBuf, 0u, kIndBytes}, 0u, aurora::FrameAccessMode::READ_WRITE});
                if (auto bound = aurora::SetComputeBindings(cullPass, std::move(cDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return std::get<aurora::FrameError>(bound);
                if (auto dispatched = context.Compute(std::move(cullPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                    return std::get<aurora::FrameError>(dispatched);

                aurora::PassResourceBindings depthBindings(shared::GetWaterDepthPassReflection());
                if (const auto err = detail::BindWaterDepthPass(depthParams, depthResources, depthBindings))
                    return *err;

                aurora::RasterDraw draw;
                draw.shader        = activeDepthShader;
                draw.scissor       = {{0, 0}, stage.extent};
                draw.depth.test    = true;
                draw.depth.write   = true;
                draw.depth.compare = reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL;
                draw.vertices.push_back({gridBinding.vbRange, sizeof(WaterMeshVertex), aurora::VertexInputRate::PER_VERTEX});
                draw.vertices.push_back(
                    {{*outMeshletBuf, 0u, outMeshletBytes}, sizeof(WaterPatchInstance), aurora::VertexInputRate::PER_INSTANCE});
                draw.attributes.assign(activeDepthAttrs.begin(), activeDepthAttrs.end());
                draw.indexed  = aurora::RasterIndexedDraw{gridBinding.ibRange, gridBinding.indexType, aurora::CmdDrawIndexed{}};
                draw.indirect = aurora::RasterIndirectDraw{{indirectBuf, 0u, sizeof(aurora::CmdDrawIndexed)}, 1u, 0u};
                pendingDepthDraws.push_back({std::move(draw), std::move(depthBindings)});
                return true;
            }
        }

        // CPU soft-meshlet fallback for contexts without transient GPU storage buffers.
        const std::span<const Vector4> activeHoles(anomalyHoles.whirlpoolHoles.data(), anomalyHoles.whirlpoolHoleCount);
        const std::span<const Vector4> activeBwPosDir(anomalyHoles.breakingHolesPosDir.data(), anomalyHoles.breakingHoleCount);
        const std::span<const Vector4> activeBwExtents(anomalyHoles.breakingHolesExtents.data(), anomalyHoles.breakingHoleCount);
        for (const auto &seed : octEntry.seeds) {
            const uint32_t parentMask = static_cast<uint32_t>(seed.scaleZStitchSubdivFlag.x + 0.5f);
            const float    mSize      = seed.originAndScaleX.w * 0.5f;
            const float    baseX      = seed.originAndScaleX.x;
            const float    baseZ      = seed.originAndScaleX.z;
            for (uint32_t cz = 0u; cz < 2u; ++cz) {
                for (uint32_t cx = 0u; cx < 2u; ++cx) {
                    const float mMinX = baseX + static_cast<float>(cx) * mSize;
                    const float mMinZ = baseZ + static_cast<float>(cz) * mSize;
                    if (detail::IsMeshletInsideAnyWhirlpoolHole(mMinX, mMinZ, mMinX + mSize, mMinZ + mSize, xzPad, activeHoles) ||
                        detail::IsMeshletInsideAnyBreakingHole(mMinX, mMinZ, mMinX + mSize, mMinZ + mSize, xzPad, activeBwPosDir,
                                                               activeBwExtents)) {
                        continue;
                    }
                    uint32_t childMask = 0u;
                    childMask |= (cx == 0u) ? (parentMask & 0x11u) : (parentMask & 0x22u);
                    childMask |= (cz == 0u) ? (parentMask & 0x44u) : (parentMask & 0x88u);
                    AddToBucket(outFallbackBuckets, meshletSubdiv, meshletSubdiv,
                                WaterPatchInstance{
                                    {mMinX, geom.elevation, mMinZ, mSize},
                                    {mSize, static_cast<float>(childMask), static_cast<float>(meshletSubdiv), 1.f},
                                });
                }
            }
        }
        return false;
    }
} // namespace sky::water
