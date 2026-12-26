//
// Shared private helpers for particle renderer backends.
//

#pragma once

#include <aurora/renderer/IRenderFeature.h>
#include <aurora/rhi/Core.h>
#include <aurora/shader/ShaderTechnique.h>
#include <particle/ParticleTypes.h>

#include <cstdint>
#include <variant>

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

    // Compiles main/reactive particle shaders once per backend lifetime with partial-init cleanup on failure.
    inline aurora::FrameOperationResult PrepareParticleShaders(aurora::FrameFeaturePrepareContext &context,
                                                               const aurora::ShaderResources      &files,
                                                               const char                         *shaderPath,
                                                               const char                         *missingSourcesMsg,
                                                               bool                                needReactive,
                                                               aurora::ShaderHandle               &mainShader,
                                                               aurora::ShaderHandle               &reactiveShader)
    {
        if (mainShader.IsValid() && (!needReactive || reactiveShader.IsValid())) {
            return aurora::FrameOperationComplete{};
        }
        if (files.mode == aurora::ShaderResourceMode::DEVELOPMENT && !files.sources) {
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, missingSourcesMsg};
        }

        const auto              info = context.GetRendererInfo();
        aurora::ShaderTechnique technique;
        technique.vertex   = {.relativePath = shaderPath, .entry = "VSMain"};
        technique.fragment = {.relativePath = shaderPath, .entry = "FSMain"};

        aurora::ShaderHandle newMain;
        aurora::ShaderHandle newReactive;
        const auto           cleanupNew = [&]() {
            if (newMain.IsValid()) {
                (void)context.DestroyShader(newMain);
            }
            if (newReactive.IsValid()) {
                (void)context.DestroyShader(newReactive);
            }
        };

        if (!mainShader.IsValid()) {
            const auto compiled = aurora::CompileShaderTechnique(files, info.backend, technique);
            if (const auto *error = std::get_if<aurora::RendererError>(&compiled)) {
                cleanupNew();
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, error->message};
            }
            const auto shader = context.CreateShader(std::get<aurora::RenderTechniqueData>(compiled));
            if (const auto *error = std::get_if<aurora::FrameError>(&shader)) {
                cleanupNew();
                return *error;
            }
            newMain = std::get<aurora::ShaderHandle>(shader);
        }

        if (needReactive && !reactiveShader.IsValid()) {
            technique.fragment.entry   = "FSReactive";
            const auto reactiveProgram = aurora::CompileShaderTechnique(files, info.backend, technique);
            if (const auto *error = std::get_if<aurora::RendererError>(&reactiveProgram)) {
                cleanupNew();
                return aurora::FrameError{aurora::FrameErrorCode::COMPILE_FAILED, error->message};
            }
            const auto reactive = context.CreateShader(std::get<aurora::RenderTechniqueData>(reactiveProgram));
            if (const auto *error = std::get_if<aurora::FrameError>(&reactive)) {
                cleanupNew();
                return *error;
            }
            newReactive = std::get<aurora::ShaderHandle>(reactive);
        }

        if (newMain.IsValid()) {
            mainShader = newMain;
        }
        if (newReactive.IsValid()) {
            reactiveShader = newReactive;
        }
        return aurora::FrameOperationComplete{};
    }

} // namespace sky::particle
