//
// Created on 2026/12/29.
//

#include "WaterRenderInternal.h"

#include <span>

namespace sky::water {
    std::variant<aurora::FrameError, detail::WaterFftPassResult>
    WaterRenderAccess::BuildFftPasses(WaterRenderFeature             &feature,
                                      aurora::FrameGraphBuildContext &context,
                                      const WaterRenderFrame         &frame)
    {
        detail::WaterFftPassResult result{};
        const uint32_t             activeDraws  = frame.drawCount;
        bool                       hasFftOcean  = false;
        const WaterRenderBodyDraw *primaryOcean = nullptr;
        for (uint32_t bodyIdx = 0u; bodyIdx < activeDraws; ++bodyIdx) {
            if (frame.draws[bodyIdx].bodyType == WaterBodyType::OCEAN) {
                primaryOcean = &frame.draws[bodyIdx];
                hasFftOcean  = true;
                break;
            }
        }

        result.params = (hasFftOcean && primaryOcean)
                            ? ResolveOceanFftRuntimeParams(primaryOcean->fft, primaryOcean->gerstner, frame.wind)
                            : OceanFftResolvedParams{};

        if (result.params.active) {
            const auto                    &fftParams = result.params;
            const float                    phaseSec  = static_cast<float>(frame.wavePhaseSeconds);
            const aurora::RasterImageView  mip0View{aurora::ImageViewType::VIEW_2D, 0u, 1u, 0u, 1u};
            const auto                    &inputs    = context.GetInputs();
            const uint64_t                 frameSeq  = inputs.prepared ? inputs.prepared->packetSequence : 0u;
            const uint64_t                 graphId   = context.GetGraphId();

            // Persistent 768x256 RGBA32_SFLOAT H0 spectrum atlas (3 cascades side-by-side).
            aurora::GraphImageHandle h0Handle{};
            bool                     needH0Init = true;
            bool                     h0Export   = false;
            if (feature.fftH0Supported) {
                aurora::Image::Descriptor h0Desc;
                h0Desc.format = aurora::PixelFormat::RGBA32_SFLOAT;
                h0Desc.extent = {detail::kFftSize * 3u, detail::kFftSize, 1u};
                h0Desc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
                if (!feature.fftH0Image.IsValid()) {
                    auto created = context.CreatePersistentImage(h0Desc);
                    if (const auto *error = std::get_if<aurora::FrameError>(&created)) {
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            feature.fftH0Supported = false;
                        } else {
                            return *error;
                        }
                    } else {
                        feature.fftH0Image = std::get<aurora::FramePersistentImage>(std::move(created));
                    }
                }
                if (feature.fftH0Supported) {
                    auto imported = context.ImportPersistentImage(feature.fftH0Image, aurora::ImageLayout::SHADER_READ_ONLY);
                    if (const auto *error = std::get_if<aurora::FrameError>(&imported)) {
                        if (error->code == aurora::FrameErrorCode::UNSUPPORTED) {
                            feature.fftH0Supported = false;
                        } else {
                            return *error;
                        }
                    } else {
                        const auto impInfo = std::get<aurora::FrameImportedImage>(imported);
                        h0Handle           = impInfo.image;
                        const bool samePendingFrame =
                            feature.pendingFftH0Key.has_value() && feature.pendingFftH0Seq.has_value() &&
                            ((frameSeq != 0u && *feature.pendingFftH0Seq == frameSeq) ||
                             (graphId != 0u && feature.pendingFftH0GraphId == graphId)) &&
                            feature.pendingFftH0Key->MatchesH0(fftParams);
                        needH0Init = !samePendingFrame && (!impInfo.initialized || !feature.fftH0Key.MatchesH0(fftParams));
                        h0Export   = needH0Init;
                    }
                }
            }
            if (!h0Handle.graph) {
                aurora::Image::Descriptor h0Desc;
                h0Desc.format = aurora::PixelFormat::RGBA32_SFLOAT;
                h0Desc.extent = {detail::kFftSize * 3u, detail::kFftSize, 1u};
                h0Desc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
                auto h0Res    = context.CreateImage(h0Desc);
                if (const auto *error = std::get_if<aurora::FrameError>(&h0Res))
                    return *error;
                h0Handle   = std::get<aurora::GraphImageHandle>(h0Res);
                needH0Init = true;
                h0Export   = false;
            }

            shared::WaterFftHorizontalParams hParams{};
            hParams.cascadeLengths       = {fftParams.cascadeLengths[0], fftParams.cascadeLengths[1], fftParams.cascadeLengths[2],
                                            fftParams.fetchMeters};
            hParams.cascadeKMin          = {fftParams.kMin[0], fftParams.kMin[1], fftParams.kMin[2], 0.f};
            hParams.cascadeKMax          = {fftParams.kMax[0], fftParams.kMax[1], fftParams.kMax[2], 0.f};
            hParams.cascadeSeeds         = {static_cast<float>(fftParams.seeds[0]), static_cast<float>(fftParams.seeds[1]),
                                            static_cast<float>(fftParams.seeds[2]), 0.f};
            hParams.cascadeAmpScales     = {fftParams.ampScales[0], fftParams.ampScales[1], fftParams.ampScales[2],
                                            fftParams.speedScale};
            hParams.cascadeDirAligns     = {fftParams.dirAligns[0], fftParams.dirAligns[1], fftParams.dirAligns[2], 0.f};
            hParams.cascadeWindXY01      = {fftParams.windCX[0], fftParams.windCZ[0], fftParams.windCX[1], fftParams.windCZ[1]};
            hParams.cascadeWindXY2AndEnv = {fftParams.windCX[2], fftParams.windCZ[2], fftParams.effectiveWind, phaseSec};

            auto hUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&hParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
            if (const auto *error = std::get_if<aurora::FrameError>(&hUni))
                return *error;
            const auto hUniRange = std::get<aurora::RasterUniformBinding>(hUni).range;

            if (needH0Init) {
                aurora::FrameComputePass initSpecPass;
                initSpecPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::FFT_INIT)];
                initSpecPass.dispatch     = aurora::CmdDispatch{3u, detail::kFftSize, 1u};
                initSpecPass.profileLabel = "water.fft.init";
                aurora::ComputeBindingDraft initDraft;
                initDraft.buffers.push_back({1u, 0u, hUniRange, 0u, aurora::FrameAccessMode::READ});
                initDraft.images.push_back({1u, 1u, h0Handle, mip0View, aurora::FrameAccessMode::WRITE});
                if (auto bound = aurora::SetComputeBindings(initSpecPass, std::move(initDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return std::get<aurora::FrameError>(bound);
                if (auto dispatched = context.Compute(std::move(initSpecPass));
                    std::holds_alternative<aurora::FrameError>(dispatched))
                    return std::get<aurora::FrameError>(dispatched);
                if (h0Export) {
                    if (auto res = context.Export(h0Handle); std::holds_alternative<aurora::FrameError>(res))
                        return std::get<aurora::FrameError>(res);
                    feature.pendingFftH0Key     = fftParams;
                    feature.pendingFftH0Seq     = frameSeq;
                    feature.pendingFftH0GraphId = graphId;
                }
            }

            aurora::Image::Descriptor tempDesc;
            tempDesc.format = aurora::PixelFormat::RGBA32_SFLOAT;
            tempDesc.extent = {detail::kFftSize * 3u, detail::kFftSize, 1u};
            tempDesc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;
            auto t0Res      = context.CreateImage(tempDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&t0Res))
                return *error;
            auto t1Res = context.CreateImage(tempDesc);
            if (const auto *error = std::get_if<aurora::FrameError>(&t1Res))
                return *error;
            const auto fftTemp0 = std::get<aurora::GraphImageHandle>(t0Res);
            const auto fftTemp1 = std::get<aurora::GraphImageHandle>(t1Res);

            aurora::Image::Descriptor dispDesc;
            dispDesc.format = aurora::PixelFormat::RGBA16_SFLOAT;
            dispDesc.extent = {detail::kFftSize, detail::kFftSize, 1u};
            dispDesc.usage  = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;

            aurora::Image::Descriptor derivDesc;
            derivDesc.format    = aurora::PixelFormat::RGBA16_SFLOAT;
            derivDesc.extent    = {detail::kFftSize, detail::kFftSize, 1u};
            derivDesc.mipLevels = detail::kFftDerivMips;
            derivDesc.usage     = aurora::ImageUsageFlagBit::STORAGE | aurora::ImageUsageFlagBit::SAMPLED;

            for (uint32_t c = 0u; c < 3u; ++c) {
                auto dRes = context.CreateImage(dispDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&dRes))
                    return *error;
                result.disp[c] = std::get<aurora::GraphImageHandle>(dRes);

                auto rRes = context.CreateImage(derivDesc);
                if (const auto *error = std::get_if<aurora::FrameError>(&rRes))
                    return *error;
                result.deriv[c] = std::get<aurora::GraphImageHandle>(rRes);
            }

            // Batched horizontal 1D IFFT for all 3 cascades.
            aurora::FrameComputePass hPass;
            hPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::FFT_HORIZ)];
            hPass.dispatch     = aurora::CmdDispatch{3u, detail::kFftSize, 1u};
            hPass.profileLabel = "water.fft.horiz";
            aurora::ComputeBindingDraft hDraft;
            hDraft.buffers.push_back({1u, 0u, hUniRange, 0u, aurora::FrameAccessMode::READ});
            hDraft.images.push_back({1u, 2u, h0Handle, mip0View, aurora::FrameAccessMode::READ});
            hDraft.images.push_back({1u, 3u, fftTemp0, mip0View, aurora::FrameAccessMode::WRITE});
            hDraft.images.push_back({1u, 4u, fftTemp1, mip0View, aurora::FrameAccessMode::WRITE});
            if (auto bound = aurora::SetComputeBindings(hPass, std::move(hDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return std::get<aurora::FrameError>(bound);
            if (auto dispatched = context.Compute(std::move(hPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return std::get<aurora::FrameError>(dispatched);

            // Batched vertical 1D IFFT and displacement/Jacobian/slope unpack for all 3 cascades.
            shared::WaterFftVerticalParams vParams{};
            vParams.lambdas    = {fftParams.lambdas[0], fftParams.lambdas[1], fftParams.lambdas[2], 0.f};
            vParams.foamBiases = {fftParams.foamBiases[0], fftParams.foamBiases[1], fftParams.foamBiases[2], fftParams.foamScale};

            auto vUni = context.WriteUniform(1u, 0u, std::as_bytes(std::span{&vParams, 1}), aurora::ShaderResourceType::UNIFORM_BUFFER);
            if (const auto *error = std::get_if<aurora::FrameError>(&vUni))
                return *error;
            aurora::FrameComputePass vPass;
            vPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::FFT_VERT)];
            vPass.dispatch     = aurora::CmdDispatch{3u, detail::kFftSize, 1u};
            vPass.profileLabel = "water.fft.vert";
            aurora::ComputeBindingDraft vDraft;
            vDraft.buffers.push_back({1u, 0u, std::get<aurora::RasterUniformBinding>(vUni).range, 0u, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 1u, fftTemp0, mip0View, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 2u, fftTemp1, mip0View, aurora::FrameAccessMode::READ});
            vDraft.images.push_back({1u, 3u, result.disp[0], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 4u, result.disp[1], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 5u, result.disp[2], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 6u, result.deriv[0], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 7u, result.deriv[1], mip0View, aurora::FrameAccessMode::WRITE});
            vDraft.images.push_back({1u, 8u, result.deriv[2], mip0View, aurora::FrameAccessMode::WRITE});
            if (auto bound = aurora::SetComputeBindings(vPass, std::move(vDraft));
                std::holds_alternative<aurora::FrameError>(bound))
                return std::get<aurora::FrameError>(bound);
            if (auto dispatched = context.Compute(std::move(vPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                return std::get<aurora::FrameError>(dispatched);

            // Single-pass hierarchical mipmap generation for derivatives (256 -> mips 1..4).
            for (uint32_t c = 0u; c < 3u; ++c) {
                aurora::FrameComputePass mPass;
                mPass.shader       = feature.shaders[static_cast<size_t>(WaterRenderFeature::Program::FFT_MIP)];
                mPass.dispatch     = aurora::CmdDispatch{16u, 16u, 1u};
                mPass.profileLabel = "water.fft.mip";
                aurora::ComputeBindingDraft mDraft;
                mDraft.images.push_back({1u, 0u, result.deriv[c], mip0View, aurora::FrameAccessMode::READ});
                for (uint32_t mip = 1u; mip < detail::kFftDerivMips; ++mip) {
                    const aurora::RasterImageView dstView{aurora::ImageViewType::VIEW_2D, mip, 1u, 0u, 1u};
                    mDraft.images.push_back({1u, mip, result.deriv[c], dstView, aurora::FrameAccessMode::WRITE});
                }
                if (auto bound = aurora::SetComputeBindings(mPass, std::move(mDraft));
                    std::holds_alternative<aurora::FrameError>(bound))
                    return std::get<aurora::FrameError>(bound);
                if (auto dispatched = context.Compute(std::move(mPass)); std::holds_alternative<aurora::FrameError>(dispatched))
                    return std::get<aurora::FrameError>(dispatched);
            }
            result.active = true;
            return result;
        }

        auto fb = EnsurePersistentColor1x1(context, feature.fftFallback, "water.fft.fallback", {0u, 0u, 0u, 0u},
                                           aurora::ClearValue{0.f, 0.f, 0.f, 0.f});
        if (const auto *error = std::get_if<aurora::FrameError>(&fb))
            return *error;
        const auto fallbackHandle = std::get<aurora::GraphImageHandle>(fb);
        for (uint32_t c = 0u; c < 3u; ++c) {
            result.disp[c]  = fallbackHandle;
            result.deriv[c] = fallbackHandle;
        }
        return result;
    }
} // namespace sky::water
