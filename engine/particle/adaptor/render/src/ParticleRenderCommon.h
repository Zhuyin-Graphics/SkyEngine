//
// Shared private helpers for particle renderer backends.
//

#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/rhi/Core.h>
#include <aurora/shader/ShaderTechnique.h>
#include <particle/ParticleTypes.h>

#include <array>
#include <cstdint>
#include <span>

namespace sky::particle {

    inline aurora::BlendState ParticleBlendState(ParticleBlendMode mode)
    {
        aurora::BlendState blend;
        blend.blendEn      = true;
        blend.writeMask    = 0xFu;
        blend.colorBlendOp = aurora::BlendOp::ADD;
        blend.alphaBlendOp = aurora::BlendOp::ADD;
        switch (mode) {
        case ParticleBlendMode::ADDITIVE:
            blend.srcColor = aurora::BlendFactor::SRC_ALPHA;
            blend.dstColor = aurora::BlendFactor::ONE;
            blend.srcAlpha = aurora::BlendFactor::ONE;
            blend.dstAlpha = aurora::BlendFactor::ONE;
            break;
        case ParticleBlendMode::PREMULTIPLIED:
            blend.srcColor = aurora::BlendFactor::ONE;
            blend.dstColor = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            blend.srcAlpha = aurora::BlendFactor::ONE;
            blend.dstAlpha = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            break;
        case ParticleBlendMode::ALPHA:
        default:
            blend.srcColor = aurora::BlendFactor::SRC_ALPHA;
            blend.dstColor = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            blend.srcAlpha = aurora::BlendFactor::ONE;
            blend.dstAlpha = aurora::BlendFactor::ONE_MINUS_SRC_ALPHA;
            break;
        }
        return blend;
    }

    // Compiles main/reactive particle shaders once per backend lifetime with atomic rollback on failure.
    inline aurora::FrameOperationResult PrepareParticleShaders(aurora::FrameFeaturePrepareContext &context,
                                                               const aurora::ShaderResources      &files,
                                                               const char                         *shaderPath,
                                                               bool                                needReactive,
                                                               aurora::ShaderHandle               &mainShader,
                                                               aurora::ShaderHandle               &reactiveShader)
    {
        std::array<aurora::ShaderBatchEntry, 2> entries{};
        entries[0].technique.vertex   = {.relativePath = shaderPath, .entry = "VSMain"};
        entries[0].technique.fragment = {.relativePath = shaderPath, .entry = "FSMain"};
        entries[0].target             = &mainShader;
        entries[0].required           = true;

        entries[1].technique.vertex   = {.relativePath = shaderPath, .entry = "VSMain"};
        entries[1].technique.fragment = {.relativePath = shaderPath, .entry = "FSReactive"};
        entries[1].target             = &reactiveShader;
        entries[1].required           = true;

        const size_t count = needReactive ? 2u : 1u;
        return aurora::PrepareShaderBatch(context, files, std::span<const aurora::ShaderBatchEntry>{entries.data(), count});
    }

} // namespace sky::particle
