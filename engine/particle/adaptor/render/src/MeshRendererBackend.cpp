#include "MeshRendererBackend.h"

#include "ParticleMeshPass.h"
#include "ParticleMeshPrimitives.h"
#include "ParticleRenderCommon.h"

#include <algorithm>
#include <aurora/renderer/PassResourceBindings.h>
#include <aurora/renderer/SceneMedium.h>
#include <cmath>
#include <particle/ParticleGpuLayout.h>
#include <span>

namespace sky::particle {
    aurora::FrameOperationResult
    MeshRendererBackend::Prepare(aurora::FrameFeaturePrepareContext &context, const aurora::ShaderResources &files, bool needReactive)
    {
        return PrepareParticleShaders(context, files, "particle/ParticleMeshRender.slang", needReactive, meshShader, reactiveShader);
    }

    aurora::FrameOperationResult MeshRendererBackend::EncodeDraw(aurora::FrameGraphBuildContext      &context,
                                                                 const aurora::SceneStageViewContext &stage,
                                                                 const aurora::FrameExtensionPayload &payload,
                                                                 const ParticleRenderDataBinding     &binding,
                                                                 const ParticleDecodedRenderer       &renderer,
                                                                 aurora::FrameRasterPass             &colorPass,
                                                                 aurora::FrameRasterPass             &reactivePass)
    {
        if (!meshShader.IsValid() || (stage.temporalResponse.graph && !reactiveShader.IsValid()))
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_STATE, "Particle mesh shader is not prepared"};
        if (renderer.textureResourceIndex >= payload.resources.size())
            return aurora::FrameOperationComplete{};

        const bool hasGpuMeshIndirect =
            (renderer.rendererIndex < binding.gpuMeshIndirectDraws.size() && binding.gpuMeshIndirectDraws[renderer.rendererIndex].has_value());
        if (!hasGpuMeshIndirect && binding.directCount == 0u)
            return aurora::FrameOperationComplete{};

        const auto image = context.ResolveImage(payload.resources[renderer.textureResourceIndex]);
        if (!image)
            return aurora::FrameOperationComplete{};

        const auto target = context.GetOutput(stage.view.view.output);
        if (!target)
            return aurora::FrameError{aurora::FrameErrorCode::INVALID_ARGUMENT, "Particle mesh output target unavailable"};

        if (!meshSampler.IsValid()) {
            aurora::Sampler::Descriptor sampler;
            sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = aurora::WrapMode::REPEAT;
            const auto created                                                 = context.CreateSampler(sampler);
            if (const auto *error = std::get_if<aurora::FrameError>(&created))
                return *error;
            meshSampler = std::get<aurora::SamplerHandle>(created);
        }

        GpuMeshRenderParams meshCfg;
        if (!renderer.paramBlockBytes.empty())
            (void)ReadGpuParamBlock(renderer.paramBlockBytes, 0u, meshCfg);

        aurora::RasterBufferRange meshVertRange;
        uint32_t                  vertexCount  = 0u;
        constexpr size_t          kTriBytes    = 6u * sizeof(Vector4);
        constexpr size_t          kVertBytes   = 2u * sizeof(Vector4);
        if (!renderer.meshVertexBytes.empty() && (renderer.meshVertexBytes.size() % kTriBytes) == 0u) {
            const auto upVerts = context.Upload(renderer.meshVertexBytes, aurora::BufferUsageFlagBit::STORAGE);
            if (const auto *err = std::get_if<aurora::FrameError>(&upVerts))
                return *err;
            meshVertRange = std::get<aurora::RasterBufferRange>(upVerts);
            vertexCount   = static_cast<uint32_t>(renderer.meshVertexBytes.size() / kVertBytes);
        } else {
            const uint32_t primRaw = static_cast<uint32_t>(
                std::clamp(meshCfg.flags.x, 0.f, static_cast<float>(static_cast<uint32_t>(ParticleMeshPrimitive::END) - 1u)) + 0.5f);
            const auto   prim    = (primRaw < static_cast<uint32_t>(ParticleMeshPrimitive::END) &&
                               static_cast<ParticleMeshPrimitive>(primRaw) != ParticleMeshPrimitive::ASSET)
                                       ? static_cast<ParticleMeshPrimitive>(primRaw)
                                       : ParticleMeshPrimitive::CUBE;
            const size_t primIdx = static_cast<size_t>(prim);
            auto        &slot    = primitives[primIdx];
            if (slot.cpuVertices.empty()) {
                slot.cpuVertices = BuildPrimitiveMeshVertices(prim);
                slot.vertexCount = static_cast<uint32_t>(slot.cpuVertices.size() / 2u);
            }
            if (slot.cpuVertices.empty() || slot.vertexCount == 0u)
                return aurora::FrameOperationComplete{};
            const auto                                 vertBytes = std::as_bytes(std::span{slot.cpuVertices});
            aurora::StagedPersistentBuffer::UploadDesc uploadDesc{};
            uploadDesc.usage         = aurora::BufferUsageFlagBit::STORAGE;
            uploadDesc.finalState    = aurora::CopyBufferState::SHADER_READ;
            uploadDesc.alignCapacity = 16u;
            uploadDesc.debugName     = "particle.mesh.primitive";
            uploadDesc.copyLabel     = "particle.mesh.upload";
            const auto staged        = slot.buffer.EnsureUploaded(context, vertBytes, uploadDesc);
            if (const auto *err = std::get_if<aurora::FrameError>(&staged)) {
                if (err->code != aurora::FrameErrorCode::UNSUPPORTED)
                    return *err;
                const auto up = context.Upload(vertBytes, aurora::BufferUsageFlagBit::STORAGE);
                if (const auto *upErr = std::get_if<aurora::FrameError>(&up))
                    return *upErr;
                meshVertRange = std::get<aurora::RasterBufferRange>(up);
            } else {
                meshVertRange = {std::get<aurora::GraphBufferHandle>(staged), 0u, static_cast<uint64_t>(vertBytes.size())};
            }
            vertexCount = slot.vertexCount;
        }

        if (vertexCount == 0u)
            return aurora::FrameOperationComplete{};

        shared::ParticleMeshParams params{};
        params.viewProjection    = stage.logicalToClip * stage.sceneToLogical * stage.view.view.projection * stage.view.view.view;
        params.emitterToWorld    = binding.emitterToWorld;
        const auto viewInv       = stage.view.view.view.Inverse();
        params.cameraRight       = {viewInv.v[0], viewInv.v[1], viewInv.v[2], 0.f};
        params.cameraUp          = {viewInv.v[4], viewInv.v[5], viewInv.v[6], 0.f};
        params.cameraPosition    = {viewInv.v[12], viewInv.v[13], viewInv.v[14], stage.view.view.projection.v[15] != 0.f ? 1.f : 0.f};

        const auto  fog            = stage.medium.medium ? *stage.medium.medium : aurora::SceneHeightFog{};
        const auto &mediumLighting = stage.medium.lighting;
        params.medium              = {fog.extinction, fog.baseHeight, 1.f / fog.scaleHeight, fog.maxDistance};
        params.mediumColor         = {fog.color.x, fog.color.y, fog.color.z,
                              renderer.blend == ParticleBlendMode::ALPHA           ? 0.f
                                      : renderer.blend == ParticleBlendMode::PREMULTIPLIED ? 1.f
                                                                                           : 2.f};
        params.meshScaleEmissive   = meshCfg.scaleEmissive;
        params.meshFlags           = {binding.simSpace == ParticleSimSpace::LOCAL ? 1.f : 0.f, binding.useIndirection ? 1.f : 0.f, meshCfg.flags.y,
                            meshCfg.flags.z};
        params.lightDir            = {0.4f, 0.85f, 0.35f, 0.f};
        params.exposure            = {stage.preExposure, stage.invPreExposure, 0.f, 0.f};
        const auto volume          = aurora::PackSceneMedium(fog);
        std::copy(volume.begin(), volume.end(), params.volume);

        aurora::PassResourceBindings bindings(shared::GetParticleMeshPassReflection());
        if (const auto r = bindings.UniformData(shared::ParticleMeshPassBindings::gParticleMesh, params);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Image(shared::ParticleMeshPassBindings::gMeshTexture, *image); std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Sampler(shared::ParticleMeshPassBindings::gMeshSampler, meshSampler);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Image(shared::ParticleMeshPassBindings::gMeshTransmittance, mediumLighting.transmittance);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Image(shared::ParticleMeshPassBindings::gMeshCloudOpticalDepth, mediumLighting.cloudOpticalDepth);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Image(shared::ParticleMeshPassBindings::gMeshMultipleScattering, mediumLighting.atmosphereIncident, {}, true);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Image(shared::ParticleMeshPassBindings::gMeshCloudScattering, mediumLighting.cloudScattering, {}, true);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Storage(shared::ParticleMeshPassBindings::gParticleStates, binding.stateBuffer);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Storage(shared::ParticleMeshPassBindings::gAliveIndices, binding.aliveIndexBuffer);
            std::holds_alternative<aurora::FrameError>(r))
            return r;
        if (const auto r = bindings.Storage(shared::ParticleMeshPassBindings::gMeshVertices, meshVertRange);
            std::holds_alternative<aurora::FrameError>(r))
            return r;

        aurora::RasterDraw draw;
        draw.shader  = meshShader;
        draw.blend   = ParticleBlendState(renderer.blend);
        draw.scissor = {{0, 0}, stage.extent};
        draw.depth   = {true, false, stage.reverseDepth ? aurora::CompareOp::GREATER_OR_EQUAL : aurora::CompareOp::LESS_OR_EQUAL};
        if (hasGpuMeshIndirect) {
            draw.indirect = *binding.gpuMeshIndirectDraws[renderer.rendererIndex];
        } else {
            draw.command = {vertexCount, binding.directCount, 0u, 0u};
        }

        const aurora::PassResourceBindings *groups[] = {&bindings};
        if (const auto applied = aurora::PassResourceBindings::Apply(context, draw, groups); std::holds_alternative<aurora::FrameError>(applied))
            return applied;

        if (stage.temporalResponse.graph) {
            auto reactive               = draw;
            reactive.shader             = reactiveShader;
            reactive.blend.blendEn      = true;
            reactive.blend.colorBlendOp = reactive.blend.alphaBlendOp = aurora::BlendOp::ADD;
            reactive.blend.srcColor = reactive.blend.dstColor = reactive.blend.srcAlpha = reactive.blend.dstAlpha = aurora::BlendFactor::ONE;
            if (const auto applied = aurora::PassResourceBindings::Apply(context, reactive, groups);
                std::holds_alternative<aurora::FrameError>(applied))
                return applied;
            reactivePass.draws.push_back(std::move(reactive));
        }
        colorPass.draws.push_back(std::move(draw));
        return aurora::FrameOperationComplete{};
    }

    void MeshRendererBackend::OnFrameCommitted(uint64_t sequence)
    {
        for (auto &p : primitives) {
            p.buffer.OnFrameCommitted(sequence);
        }
    }

    void MeshRendererBackend::OnFrameDiscarded(uint64_t sequence)
    {
        for (auto &p : primitives) {
            p.buffer.OnFrameDiscarded(sequence);
        }
    }

    void MeshRendererBackend::OnRetired()
    {
        meshShader     = {};
        reactiveShader = {};
        meshSampler    = {};
        for (auto &p : primitives) {
            p.buffer.Reset();
            p.cpuVertices.clear();
            p.vertexCount = 0u;
        }
    }

} // namespace sky::particle
